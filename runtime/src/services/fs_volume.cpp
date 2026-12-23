// SPDX-License-Identifier: GPL-3.0-or-later
// Host-folder volumes for fsp-srv; see fs_volume.h for the model. The journal idea (committed folder, copy-on-write work folder,
// tombstones, commit decided by one rename) is from smo-recomp runtime/fs/nnfs.c (GPL-3.0); the code is new.
#define _SILENCE_CXX20_U8PATH_DEPRECATION_WARNING
#include "fs_volume.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>

#include "nxrt/log.h"
#include "nxrt/memory.h"
#include "nxrt/mod_notice.h"
#include "nxrt/write_watch.h"

namespace stdfs = std::filesystem;

namespace nxrt::services::fs {

namespace {

std::atomic<int> g_crash_point{0};

stdfs::path u8(const std::string& s) { return stdfs::u8path(s); }
std::string to_u8(const stdfs::path& p) {
    auto s = p.u8string();
    return std::string(s.begin(), s.end());
}

std::string rel_of(const std::string& path) { return path.size() > 1 ? path.substr(1) : std::string(); }

std::string parent_of(const std::string& path) {
    const size_t i = path.rfind('/');
    return i == 0 || i == std::string::npos ? std::string("/") : path.substr(0, i);
}

// Errors that pass by themselves in most cases: another program holds the file (an antivirus scanning it, a cloud or backup program
// copying it). Such a hold also shows as "access denied" (a file being deleted, a folder in use) or, when a file is cut to a new size
// while a scanner has it mapped, as ERROR_USER_MAPPED_FILE.
bool is_held(DWORD err) {
    return err == ERROR_SHARING_VIOLATION || err == ERROR_LOCK_VIOLATION || err == ERROR_ACCESS_DENIED || err == ERROR_USER_MAPPED_FILE;
}

// Runs `op` (returns 0 or a Windows error) again for `ms` while it fails because the file is held. Returns the last result.
template <class Op>
DWORD retry_held(Op op, DWORD ms = 1000) {
    const ULONGLONG until = GetTickCount64() + ms;
    for (;;) {
        const DWORD err = op();
        if (!err || !is_held(err) || GetTickCount64() >= until) return err;
        Sleep(10);
    }
}

// GetLastError() of a call that failed, never 0.
DWORD last_error() {
    const DWORD err = GetLastError();
    return err ? err : ERROR_GEN_FAILURE;
}

// Tells the player on screen, each kind of message at most once in 10 s (one failed save fails in several places) until a commit works
// again. No longer than that: a player who saves again must hear that it failed again.
enum NoticeKind { kNoticeNotSaved, kNoticeUnfinished, kNoticeUnread, kNoticeKinds };
std::atomic<ULONGLONG> g_notice_until[kNoticeKinds];
void notice(NoticeKind kind, const std::string& text) {
    const ULONGLONG now = GetTickCount64();
    ULONGLONG until = g_notice_until[kind].load();
    if (now < until || !g_notice_until[kind].compare_exchange_strong(until, now + 10000)) return;
    modnotice::post(modnotice::kHostOwner, kind == kNoticeUnread ? modnotice::kLevelWarning : modnotice::kLevelError, text.c_str());
}
void notice_not_saved(DWORD err) {
    notice(kNoticeNotSaved, "The game could not be saved: " + host_error_text(err) + ". Fix this, then save again.");
}

// What went wrong with the changes made to a journalled volume since its last commit. Its open files share it (they can outlive the volume).
struct Changes {
    std::mutex mu;                       // taken after Volume::Impl::mu, or alone
    std::map<std::string, bool> bad;     // paths with a change Windows refused; true: the file's content may be half written
    bool redo = false;                   // the last commit failed only at its marker rename, and nothing was changed since

    void changed() {
        std::lock_guard<std::mutex> lk(mu);
        redo = false;
    }
    void failed(const std::string& path, const char* what, DWORD err, bool torn) {
        {
            std::lock_guard<std::mutex> lk(mu);
            redo = false;
            bad[path] |= torn;
        }
        NXLOG_E("fs", "save data: %s %s failed (Windows error %lu): this save will not be committed", what, path.c_str(), static_cast<unsigned long>(err));
        notice_not_saved(err);
    }
    // The path is right again: made anew or deleted (`whole`), or opened for writing after an open that failed.
    void settled(const std::string& path, bool whole) {
        std::lock_guard<std::mutex> lk(mu);
        redo = false;
        const auto it = bad.find(path);
        if (it != bad.end() && (whole || !it->second)) bad.erase(it);
    }
};

// FlushFileBuffers; true as well on a file system without the call (some network and virtual drives).
bool flush_handle(HANDLE h) {
    if (FlushFileBuffers(h)) return true;
    const DWORD err = GetLastError();
    return err == ERROR_INVALID_FUNCTION || err == ERROR_NOT_SUPPORTED;
}

// Positioned I/O on a Win32 handle (several threads may call it at once). `changes`: a journalled volume's file open for writing; null
// for every other file.
class HostFile final : public VFile {
public:
    HostFile(HANDLE h, uint32_t mode, const std::string& path, std::shared_ptr<Changes> changes)
        : h_(h), mode_(mode), path_(path), changes_(std::move(changes)) {}
    ~HostFile() override {
        if (h_ != INVALID_HANDLE_VALUE) CloseHandle(h_);
    }
    uint32_t read(int64_t offset, void* dst, uint64_t size, uint64_t* got) override {
        *got = 0;
        if (offset < 0) return rc::kOutOfRange;
        if (!(mode_ & kModeRead)) return rc::kReadNotPermitted;
        uint8_t* d = static_cast<uint8_t*>(dst);
        mem::heap_touch(reinterpret_cast<uint64_t>(d), size);   // [memory] heap_lazy_commit: ReadFile fails on uncommitted pages
        const mem::ww::OsWriteScope ws(d, size);   // ReadFile fails on a page the write tracker made read-only
        while (size) {
            const DWORD chunk = static_cast<DWORD>(std::min<uint64_t>(size, 0x40000000));
            OVERLAPPED ov{};
            ov.Offset = static_cast<DWORD>(static_cast<uint64_t>(offset) & 0xFFFFFFFFu);
            ov.OffsetHigh = static_cast<DWORD>(static_cast<uint64_t>(offset) >> 32);
            DWORD n = 0;
            if (!ReadFile(h_, d, chunk, &n, &ov)) {
                if (GetLastError() == ERROR_HANDLE_EOF) break;
                return rc::kGenericFailure;
            }
            if (n == 0) break;
            *got += n;
            d += n;
            offset += n;
            size -= n;
            if (n < chunk) break;
        }
        return 0;
    }
    uint32_t write(int64_t offset, const void* src, uint64_t size) override {
        if (offset < 0) return rc::kOutOfRange;
        if (!(mode_ & kModeWrite)) return rc::kWriteNotPermitted;
        int64_t cur = 0;
        get_size(&cur);
        if (static_cast<uint64_t>(offset) + size > static_cast<uint64_t>(cur) && !(mode_ & kModeAppend)) return rc::kNoAppend;
        const uint8_t* s = static_cast<const uint8_t*>(src);
        mem::heap_touch(reinterpret_cast<uint64_t>(s), size);   // [memory] heap_lazy_commit: WriteFile fails on uncommitted pages
        const mem::ww::OsReadScope rs(s, size);   // WriteFile fails on a page the write tracker guarded (a deferred GPU result)
        if (changes_) changes_->changed();
        while (size) {
            const DWORD chunk = static_cast<DWORD>(std::min<uint64_t>(size, 0x40000000));
            OVERLAPPED ov{};
            ov.Offset = static_cast<DWORD>(static_cast<uint64_t>(offset) & 0xFFFFFFFFu);
            ov.OffsetHigh = static_cast<DWORD>(static_cast<uint64_t>(offset) >> 32);
            DWORD n = 0;
            const DWORD err = tried([&]() -> DWORD { return WriteFile(h_, s, chunk, &n, &ov) ? (n ? 0 : ERROR_WRITE_FAULT) : last_error(); });
            if (err) return refused("writing", err);
            s += n;
            offset += n;
            size -= n;
        }
        return 0;
    }
    uint32_t flush() override {
        if (!(mode_ & kModeWrite) || flush_handle(h_)) return 0;
        return refused("flushing", last_error());
    }
    uint32_t set_size(int64_t size) override {
        if (!(mode_ & kModeWrite)) return rc::kWriteNotPermitted;
        if (size < 0) return rc::kOutOfRange;
        std::lock_guard<std::mutex> lk(size_mu_);
        LARGE_INTEGER li;
        li.QuadPart = size;
        if (changes_) changes_->changed();
        const DWORD err = tried([&]() -> DWORD { return SetFilePointerEx(h_, li, nullptr, FILE_BEGIN) && SetEndOfFile(h_) ? 0 : last_error(); });
        return err ? refused("sizing", err) : 0;
    }
    uint32_t get_size(int64_t* size) override {
        LARGE_INTEGER li;
        if (!GetFileSizeEx(h_, &li)) return rc::kGenericFailure;
        *size = li.QuadPart;
        return 0;
    }

private:
    template <class Op>
    DWORD tried(Op op) {
        return changes_ ? retry_held(op) : op();
    }
    uint32_t refused(const char* what, DWORD err) {
        if (changes_) changes_->failed(path_, what, err, true);
        return rc::kGenericFailure;
    }

    HANDLE h_;
    uint32_t mode_;
    std::string path_;
    std::shared_ptr<Changes> changes_;
    std::mutex size_mu_;
};

HANDLE open_host(const stdfs::path& p, bool write, DWORD disposition) {
    return CreateFileW(p.c_str(), write ? (GENERIC_READ | GENERIC_WRITE) : GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                       nullptr, disposition, FILE_ATTRIBUTE_NORMAL, nullptr);
}

// Writes a file's data out of the OS cache (before a commit is decided). False, with GetLastError(), only when the flush itself fails
// (a write error). A file that can't be opened for it (held by a backup or sync tool without write sharing, a read-only copy) and a file
// system without the call (ERROR_INVALID_FUNCTION, ERROR_NOT_SUPPORTED: some network and virtual drives) pass, as before: a commit is
// not refused for them.
bool flush_to_disk(const stdfs::path& p) {
    HANDLE h = CreateFileW(p.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        NXLOG_W("fs", "commit: %s could not be opened to write it to disk (error %lu); committed from the cache", to_u8(p).c_str(),
                static_cast<unsigned long>(GetLastError()));
        return true;
    }
    const bool ok = flush_handle(h);
    const DWORD err = ok ? 0 : GetLastError();
    CloseHandle(h);
    SetLastError(err);
    return ok;
}

bool pid_alive(DWORD pid) {
    HANDLE p = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!p) return GetLastError() == ERROR_ACCESS_DENIED;
    const bool alive = WaitForSingleObject(p, 0) == WAIT_TIMEOUT;
    CloseHandle(p);
    return alive;
}

// A mutex shared by every process that opens the same save folder: commit and recovery do not interleave.
class RootLock {
public:
    explicit RootLock(const std::string& root) {
        size_t h = std::hash<std::string>{}(root);
        wchar_t name[64];
        std::swprintf(name, 64, L"nxrt_save_%016llx", static_cast<unsigned long long>(h));
        m_ = CreateMutexW(nullptr, FALSE, name);
        if (m_) WaitForSingleObject(m_, INFINITE);
    }
    ~RootLock() {
        if (m_) {
            ReleaseMutex(m_);
            CloseHandle(m_);
        }
    }

private:
    HANDLE m_ = nullptr;
};

// Applies a decided commit. Marker lines: "W <work folder>", "R <committed folder>", then "D rel" (delete), "M rel" (make folder),
// "F rel" (move file work -> committed). Every step can be repeated, so a commit interrupted here is finished by running it again.
// Returns the number of steps, -1 when the marker cannot be read or a step fails: a delete or a folder that fails, a move that fails, or
// an F whose file is neither in the work folder nor already in the committed one. The other steps still run, and the marker stays, to be
// run again (outside review, Dec 2026: failed deletes and folders and missing files were counted as done and the marker removed). `stop_after` (> 0) stops after that many steps (crash simulation).
//
// The W and R paths are the ones the commit was decided with. The save folder may have moved since, with its marker and work folder in
// it (the per-update layout change renames save to save-131072, launcher and game: fefw_main.cpp flip_layout, layout.rs), so a marker
// is run where it is now: R is the marker's own path without ".commit", W the folder of W's name beside it (marker_paths).
//
// A run again must not undo what the first run did. The D lines come first, and a path deleted and then written again before the commit
// (delete X, write X; or a folder deleted and made again with new files) has both a D and an F line: a second run would delete the X the
// first run moved in, and its F would find no work file left to move, so X was lost. So an F whose work file is gone and whose committed
// file is there was already moved, and a D keeps it (and the folders on its way), deleting everything else under the D's path.
namespace {
// The committed folder and work folder a marker stands for where the marker is now (see apply_marker): `root` is the marker's path without
// ".commit", `work` the folder named by its W line, taken beside `root`. `named_root` is the R line as written. Paths stay empty when
// the marker has no such line.
struct MarkerPaths {
    stdfs::path work, root, named_root;
};
MarkerPaths marker_paths(const stdfs::path& marker, const std::vector<std::string>& lines) {
    MarkerPaths m;
    stdfs::path named_work;
    for (const std::string& line : lines) {
        if (line.size() <= 2) continue;
        if (line[0] == 'W') named_work = u8(line.substr(2));
        else if (line[0] == 'R') m.named_root = u8(line.substr(2));
    }
    const std::string name = to_u8(marker.filename());
    static constexpr char kSuffix[] = ".commit";
    const size_t n = sizeof kSuffix - 1;
    if (!m.named_root.empty() && name.size() > n && name.compare(name.size() - n, n, kSuffix) == 0)
        m.root = marker.parent_path() / u8(name.substr(0, name.size() - n));
    else
        m.root = m.named_root;   // not named <root>.commit (never written so): as written
    if (!named_work.empty() && !named_work.filename().empty()) m.work = m.root.parent_path() / named_work.filename();
    return m;
}
std::vector<std::string> marker_lines(const stdfs::path& marker, bool* ok = nullptr) {
    std::vector<std::string> lines;
    std::ifstream in(marker, std::ios::binary);
    if (ok) *ok = static_cast<bool>(in);
    std::string line;
    while (std::getline(in, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
        if (line.size() >= 3) lines.push_back(line);
    }
    return lines;
}
// The work folder a marker names (its W line, beside the marker); empty when it can't be read.
stdfs::path marker_work(const stdfs::path& marker) { return marker_paths(marker, marker_lines(marker)).work; }
// Deletes `at` (the committed copy of `rel`) except the kept paths at or below it. False, with `err`, when something that had to go
// could not be deleted (or its folder listed).
bool remove_all_but(const stdfs::path& at, const std::string& rel, const std::set<std::string>& kept, std::error_code& err) {
    bool inside = false;
    for (const std::string& k : kept)
        if (k == rel || (k.size() > rel.size() && k.compare(0, rel.size(), rel) == 0 && k[rel.size()] == '/')) {
            if (k == rel) return true;
            inside = true;
        }
    std::error_code ec;
    if (!inside) {
        stdfs::remove_all(at, ec);
        if (ec) err = ec;
        return !ec;
    }
    if (!stdfs::is_directory(at, ec)) return true;
    std::vector<std::pair<stdfs::path, std::string>> children;
    for (stdfs::directory_iterator it(at, ec), end; !ec && it != end; it.increment(ec))
        children.emplace_back(it->path(), rel + "/" + to_u8(it->path().filename()));
    if (ec) {
        err = ec;
        return false;
    }
    bool all = true;
    for (const auto& [p, r] : children) all = remove_all_but(p, r, kept, err) && all;
    return all;
}
}  // namespace

int apply_marker(const stdfs::path& marker, int stop_after = 0) {
    bool readable = false;
    const std::vector<std::string> lines = marker_lines(marker, &readable);
    if (!readable) return -1;
    const MarkerPaths mp = marker_paths(marker, lines);
    const stdfs::path work = mp.work, root = mp.root;
    std::error_code ec;
    if (!root.empty() && root != mp.named_root)
        NXLOG_W("fs", "commit: the save folder moved after this commit was decided (%s): it is finished in %s", to_u8(mp.named_root).c_str(),
                to_u8(root).c_str());
    std::set<std::string> moved;   // F lines a run before this one already applied
    if (!work.empty() && !root.empty())
        for (const std::string& line : lines)
            if (line[0] == 'F') {
                const std::string arg = line.substr(2);
                if (!stdfs::exists(work / u8(arg), ec) && stdfs::exists(root / u8(arg), ec)) moved.insert(arg);
            }
    int n = 0;
    bool failed = false;   // a step that failed: the others still run (each left undone would be lost if a later commit replaces this marker)
    for (const std::string& line : lines) {
        const std::string arg = line.substr(2);
        if (line[0] == 'W' || line[0] == 'R' || work.empty() || root.empty()) continue;
        if (line[0] == 'D') {
            ec.clear();
            if (moved.empty()) stdfs::remove_all(root / u8(arg), ec);
            else remove_all_but(root / u8(arg), arg, moved, ec);
            if (ec) {
                NXLOG_E("fs", "commit: deleting %s failed: %s", arg.c_str(), ec.message().c_str());
                failed = true;
            }
            n++;
        } else if (line[0] == 'M') {
            ec.clear();
            stdfs::create_directories(root / u8(arg), ec);
            if (ec || !stdfs::is_directory(root / u8(arg), ec)) {
                NXLOG_E("fs", "commit: making the folder %s failed: %s", arg.c_str(), ec ? ec.message().c_str() : "a file is in its place");
                failed = true;
            }
            n++;
        } else if (line[0] == 'F') {
            const stdfs::path a = work / u8(arg), b = root / u8(arg);
            ec.clear();
            const bool staged = stdfs::exists(a, ec);
            if (ec) {
                NXLOG_E("fs", "commit: checking %s failed: %s", arg.c_str(), ec.message().c_str());
                failed = true;
            } else if (staged) {
                stdfs::create_directories(b.parent_path(), ec);
                ec.clear();
                stdfs::rename(a, b, ec);
                if (ec) {
                    NXLOG_E("fs", "commit: moving %s failed: %s", arg.c_str(), ec.message().c_str());
                    failed = true;
                }
            } else if (!stdfs::is_regular_file(b, ec)) {   // moved by a run before this one, or lost
                NXLOG_E("fs", "commit: %s is neither in %s nor in %s%s%s", arg.c_str(), to_u8(work).c_str(), to_u8(root).c_str(),
                        ec ? ": " : "", ec ? ec.message().c_str() : "");
                failed = true;
            }
            n++;
        } else {
            continue;
        }
        if (stop_after > 0 && n >= stop_after) return n;
    }
    if (failed) return -1;   // the marker stays: the next run tries what is left (the steps done are skipped or repeated harmlessly)
    stdfs::remove(marker, ec);
    return n;
}

}  // namespace

// ---- path hygiene ----------------------------------------------------------------------------------------------------------------

bool normalize_path(const char* raw, size_t max_len, std::string* out, uint32_t* err) {
    out->clear();
    if (!raw) {
        *err = rc::kInvalidArgument;
        return false;
    }
    size_t n = 0;
    while (n < max_len && raw[n]) n++;
    if (n == max_len) {   // no terminator inside the buffer
        *err = rc::kTooLongPath;
        return false;
    }
    if (n > 0x300) {
        *err = rc::kTooLongPath;
        return false;
    }
    if (n == 0 || raw[0] != '/') {
        *err = rc::kInvalidArgument;
        return false;
    }
    std::string cur;
    std::vector<std::string> parts;
    for (size_t i = 0; i <= n; ++i) {
        const char c = i < n ? raw[i] : '/';
        if (c == '/') {
            if (cur == "." || cur == "..") {
                *err = rc::kInvalidArgument;
                return false;
            }
            if (!cur.empty()) parts.push_back(cur);
            cur.clear();
        } else if (c == '\\' || static_cast<unsigned char>(c) < 0x20 || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|') {
            *err = rc::kInvalidArgument;
            return false;
        } else {
            cur += c;
        }
    }
    for (const std::string& p : parts) {
        *out += "/";
        *out += p;
    }
    if (out->empty()) *out = "/";
    return true;
}

std::string host_error_text(uint32_t err) {
    switch (err) {
        case ERROR_DISK_FULL:
        case ERROR_HANDLE_DISK_FULL:
        case ERROR_DISK_QUOTA_EXCEEDED: return "the disk is full";
        case ERROR_WRITE_PROTECT: return "the disk is write-protected";
        case ERROR_SHARING_VIOLATION:
        case ERROR_LOCK_VIOLATION:
        case ERROR_USER_MAPPED_FILE: return "another program (antivirus, cloud backup) is holding the save files";
        case ERROR_ACCESS_DENIED: return "Windows denies access to the save files (antivirus, cloud backup, or a read-only file or folder)";
        default: return "Windows error " + std::to_string(err);
    }
}

// ---- Volume ----------------------------------------------------------------------------------------------------------------------

namespace {
// Save folders whose last commit failed at its marker rename and is tried once more at unmount (~Volume). A new mount of the same folder
// waits for that: it starts by clearing the work folder, which holds the save.
std::mutex g_redo_mu;
std::set<std::wstring> g_redo_roots;
}  // namespace

struct Volume::Impl {
    stdfs::path root, work, marker, journal_file;
    std::mutex mu;
    std::set<std::string> tomb;   // committed paths deleted since the last commit (journalled volumes)
    std::set<std::string> failed_tombs;   // the deletions of this mount's last commit whose apply failed (its marker stays)
    bool journal = false, ro = false, ok = false;
    DWORD open_err = 0;                   // why ok is false
    int work_serial = 0;
    const std::shared_ptr<Changes> changes = std::make_shared<Changes>();

    template <class Op>
    DWORD tried(Op op) const {
        return journal ? retry_held(op) : op();
    }
    // A change to the save that Windows refused (`err`; never an ordinary answer such as "not found"): the next commit is refused.
    uint32_t refused(const std::string& path, const char* what, DWORD err) {
        if (journal) changes->failed(path, what, err, false);
        return rc::kGenericFailure;
    }

    // Empties the work folder. When something in it can't be deleted, another folder is used, so that nothing left there is committed
    // later (recover() removes it once this process has ended).
    void fresh_work() {
        const std::string base = to_u8(root) + ".work." + std::to_string(GetCurrentProcessId());
        if (work.empty()) work = u8(base);
        std::error_code ec;
        for (int i = 0; i < 100; ++i) {
            stdfs::remove_all(work, ec);
            if (!stdfs::exists(work, ec)) break;
            work = u8(base + "." + std::to_string(++work_serial));
        }
        stdfs::create_directories(work, ec);
        if (ec) open_err = static_cast<DWORD>(ec.value());
    }
    // The work folder of a decided commit of this process that could not be finished; empty when there is none.
    stdfs::path unfinished_work() const {
        std::error_code ec;
        if (!stdfs::exists(marker, ec)) return {};
        const stdfs::path kept = marker_work(marker);
        const std::wstring own = root.filename().native() + L".work." + std::to_wstring(GetCurrentProcessId());
        const std::wstring name = kept.filename().native();   // names only: both are in the same folder, and its separators can differ
        return name == own || name.compare(0, own.size() + 1, own + L".") == 0 ? kept : stdfs::path();
    }
    // The work folder for the changes after a commit, a refused one or a mount: empty, or, while a decided commit is unfinished, a copy of
    // what that one has left. The game sees and commits those files as before, and the unfinished commit's own folder is not written
    // again: a save refused later can be dropped without taking files from it, or leaving its own there.
    void start_work() {
        const stdfs::path kept = unfinished_work();
        if (kept.empty()) return fresh_work();
        std::error_code ec;
        if (!work.empty() && work.filename() != kept.filename()) stdfs::remove_all(work, ec);
        do work = u8(to_u8(root) + ".work." + std::to_string(GetCurrentProcessId()) + "." + std::to_string(++work_serial));
        while (stdfs::exists(work, ec));
        ec.clear();
        stdfs::copy(kept, work, stdfs::copy_options::recursive, ec);
        if (!ec) return;
        NXLOG_W("fs", "commit %s: the unfinished commit's files could not be copied (%s): its folder is used", to_u8(root).c_str(), ec.message().c_str());
        stdfs::remove_all(work, ec);
        work = kept;
    }
    // The commit failed at its rename only: ~Volume tries it once more.
    void keep_for_redo() {
        {
            std::lock_guard<std::mutex> lk(changes->mu);
            changes->redo = true;
        }
        std::lock_guard<std::mutex> lk(g_redo_mu);
        g_redo_roots.insert(root.native());
    }

    bool direct() const { return !journal; }
    stdfs::path cpath(const std::string& path) const { return root / u8(rel_of(path)); }
    stdfs::path wpath(const std::string& path) const { return (journal ? work : root) / u8(rel_of(path)); }

    // The committed layer shows `path` unless it or one of its parents was deleted since the last commit.
    bool committed_visible(const std::string& path) const {
        if (!journal) return false;   // direct volumes have one layer (wpath == cpath)
        for (size_t i = 1; i <= path.size(); ++i)
            if (i == path.size() || path[i] == '/')
                if (tomb.count(path.substr(0, i))) return false;
        std::error_code ec;
        return stdfs::exists(cpath(path), ec);
    }

    struct Found {
        bool exists = false, is_dir = false, in_work = false;
        stdfs::path host;
    };
    Found lookup(const std::string& path) const {
        Found f;
        std::error_code ec;
        if (path == "/") {
            f.exists = f.is_dir = f.in_work = true;
            f.host = wpath(path);
            return f;
        }
        const stdfs::path w = wpath(path);
        if (stdfs::exists(w, ec)) {
            f.exists = f.in_work = true;
            f.is_dir = stdfs::is_directory(w, ec);
            f.host = w;
            return f;
        }
        if (committed_visible(path)) {
            const stdfs::path c = cpath(path);
            f.exists = true;
            f.is_dir = stdfs::is_directory(c, ec);
            f.host = c;
        }
        return f;
    }

    DWORD make_work_dirs(const std::string& path) const {
        return tried([&]() -> DWORD {
            std::error_code ec;
            stdfs::create_directories(wpath(path), ec);
            return static_cast<DWORD>(ec.value());
        });
    }

    // The parents of `path` exist as directories (in some layer); creates them in the work layer.
    uint32_t ensure_parents(const std::string& path) {
        const std::string par = parent_of(path);
        const Found f = lookup(par);
        if (!f.exists || !f.is_dir) return rc::kPathNotFound;
        const DWORD err = make_work_dirs(par);
        return err ? refused(path, "making the folder of", err) : 0;
    }

    // Makes sure a committed file also exists in the work layer (copy on write).
    uint32_t materialize_file(const std::string& path) {
        std::error_code ec;
        if (!journal || stdfs::exists(wpath(path), ec)) return 0;
        if (!committed_visible(path)) return rc::kPathNotFound;
        if (const uint32_t r = ensure_parents(path)) return r;
        const DWORD err = tried([&]() -> DWORD { return CopyFileW(cpath(path).c_str(), wpath(path).c_str(), FALSE) ? 0 : last_error(); });
        if (!err) return 0;
        stdfs::remove(wpath(path), ec);   // half a copy would be read, and committed, as the file
        return refused(path, "copying", err);
    }

    // Deletes what the work layer holds at `path` (a file or a folder with all in it). When that fails the game is still told it worked,
    // as it always was (it may not handle another answer to a delete), and the next commit of a save is refused.
    void remove_work(const std::string& path) {
        const DWORD err = tried([&]() -> DWORD {
            std::error_code ec;
            stdfs::remove_all(wpath(path), ec);
            return static_cast<DWORD>(ec.value());
        });
        if (err) refused(path, "deleting", err);
        else changes->settled(path, true);
    }

    // Renames in the work layer.
    uint32_t rename_work(const std::string& from, const std::string& to) {
        const DWORD err = tried([&]() -> DWORD {
            std::error_code ec;
            stdfs::rename(wpath(from), wpath(to), ec);
            return static_cast<DWORD>(ec.value());
        });
        if (err) return refused(from, "renaming", err);
        changes->changed();
        return 0;
    }

    // Copies the visible committed subtree under `path` into the work layer (before a directory rename).
    uint32_t materialize_tree(const std::string& path) {
        std::vector<DirItem> items;
        if (const uint32_t r = list(path, &items)) return r;
        if (const DWORD err = make_work_dirs(path)) return refused(path, "making the folder", err);
        for (const DirItem& it : items) {
            const std::string child = (path == "/" ? "" : path) + "/" + it.name;
            if (it.is_dir) {
                if (const uint32_t r = materialize_tree(child)) return r;
            } else if (const uint32_t r = materialize_file(child)) {
                return r;
            }
        }
        return 0;
    }

    uint32_t list(const std::string& path, std::vector<DirItem>* out) {
        const Found f = lookup(path);
        if (!f.exists || !f.is_dir) return rc::kPathNotFound;
        std::map<std::string, DirItem> m;
        std::error_code ec;
        auto scan = [&](const stdfs::path& dir, bool committed) {
            for (stdfs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
                DirItem d;
                d.name = to_u8(it->path().filename());
                const std::string child = (path == "/" ? "" : path) + "/" + d.name;
                if (committed && tomb.count(child)) continue;
                std::error_code e2;
                d.is_dir = it->is_directory(e2);
                d.size = d.is_dir ? 0 : static_cast<int64_t>(it->file_size(e2));
                if (committed && m.count(d.name)) continue;
                m[d.name] = d;
            }
        };
        if (stdfs::exists(wpath(path), ec)) scan(wpath(path), false);
        if (journal && committed_visible(path)) scan(cpath(path), true);
        out->clear();
        for (auto& kv : m) out->push_back(kv.second);
        std::sort(out->begin(), out->end(), [](const DirItem& a, const DirItem& b) { return a.name < b.name; });
        return 0;
    }

    uint64_t used(const std::string& path) {
        std::vector<DirItem> items;
        if (list(path, &items)) return 0;
        uint64_t total = 0;
        for (const DirItem& it : items) {
            const std::string child = (path == "/" ? "" : path) + "/" + it.name;
            total += it.is_dir ? used(child) : static_cast<uint64_t>(it.size);
        }
        return total;
    }
};

Volume::Volume(const std::string& root, bool journal, bool read_only, uint64_t capacity)
    : p_(std::make_unique<Impl>()), capacity_(capacity), journal_(journal), read_only_(read_only) {
    Impl& s = *p_;
    s.root = u8(root);
    s.journal = journal;
    s.ro = read_only;
    std::error_code ec;
    if (journal && read_only) {
        // A read-only mount sees the committed save only. It shares this process's work folder name with a writable mount of the
        // same save, so it must not touch that folder (it removed the writable mount's uncommitted writes): it reads the committed
        // folder as a direct volume, after finishing a decided commit like any mount.
        s.journal = false;
        stdfs::create_directories(s.root, ec);      // as a writable mount would (an empty save reads as empty)
        recover(root);
        s.ok = stdfs::is_directory(s.root, ec);
    } else if (journal) {
        for (int i = 0; i < 300; ++i) {   // the mount before this one is still trying its last commit again (see g_redo_roots)
            {
                std::lock_guard<std::mutex> lk(g_redo_mu);
                if (!g_redo_roots.count(s.root.native())) break;
            }
            Sleep(10);
        }
        stdfs::create_directories(s.root, ec);
        if (ec) s.open_err = static_cast<DWORD>(ec.value());
        recover(root);
        s.marker = stdfs::path(s.root.string() + ".commit");
        s.journal_file = stdfs::path(s.root.string() + ".journal." + std::to_string(GetCurrentProcessId()));
        // A second open in this process starts from the committed state and the files of a decided commit that could not be finished.
        s.start_work();
        s.ok = stdfs::is_directory(s.root, ec) && stdfs::is_directory(s.work, ec);
    } else {
        s.ok = stdfs::is_directory(s.root, ec);
        if (!s.ok && !read_only) {
            stdfs::create_directories(s.root, ec);
            s.ok = stdfs::is_directory(s.root, ec);
        }
    }
}

Volume::~Volume() {
    if (!p_ || !p_->journal) return;
    std::error_code ec;
    // The last commit failed only because its change list could not be renamed, and nothing was changed since: the work folder holds that
    // whole save, so it is tried once more before the folder is dropped. (After a write that failed the game skips Commit on purpose:
    // that save is never committed here.)
    bool redo = false;
    {
        std::lock_guard<std::mutex> lk(p_->changes->mu);
        redo = p_->changes->redo;
    }
    if (redo && commit() == 0) {
        NXLOG_I("fs", "commit %s: the save that could not be committed before is committed now", to_u8(p_->root).c_str());
        modnotice::post(modnotice::kHostOwner, modnotice::kLevelSuccess, "The game was saved after all.");
    }
    // A decided commit that was not finished keeps its work folder: the next open rolls it forward. Otherwise the uncommitted
    // changes are dropped, as they are when a save is unmounted on the console without Commit.
    if (p_->unfinished_work().filename() != p_->work.filename()) stdfs::remove_all(p_->work, ec);
    std::lock_guard<std::mutex> lk(g_redo_mu);
    g_redo_roots.erase(p_->root.native());
}

bool Volume::ok() const { return p_->ok; }
uint32_t Volume::open_error() const { return p_->open_err; }

void Volume::set_crash_point_for_tests(int point) { g_crash_point = point; }

void Volume::recover(const std::string& root_s) {
    const stdfs::path root = u8(root_s);
    RootLock lock(root_s);
    std::error_code ec;
    const stdfs::path marker(root.string() + ".commit");
    if (stdfs::exists(marker, ec)) {
        const int n = apply_marker(marker);
        if (n < 0) {
            // The rest of the decided commit is in the work folder its marker names: that folder is kept (the leftovers of other
            // processes are still cleaned below), and the next start runs the marker again.
            NXLOG_E("fs", "a commit of %s was interrupted after it was decided and could not be finished now: it is kept for the next start",
                    root_s.c_str());
        } else
            NXLOG_W("fs", "a commit of %s was interrupted after it was decided: finished now (%d changes)", root_s.c_str(), n);
    }
    // Work folders and journals of processes that no longer run.
    const stdfs::path dir = root.parent_path();
    const std::string stem = root.filename().string();
    for (stdfs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = it->path().filename().string();
        if (name.compare(0, stem.size(), stem) != 0) continue;
        const std::string tail = name.substr(stem.size());
        const bool is_work = tail.rfind(".work.", 0) == 0, is_journal = tail.rfind(".journal.", 0) == 0;
        if (!is_work && !is_journal) continue;
        const DWORD pid = static_cast<DWORD>(std::strtoul(tail.c_str() + (is_work ? 6 : 9), nullptr, 10));
        if (!pid || pid == GetCurrentProcessId() || pid_alive(pid)) continue;
        if (is_work && stdfs::exists(marker, ec) && marker_work(marker) == it->path()) continue;   // a kept commit's files
        std::error_code e2;
        stdfs::remove_all(it->path(), e2);
        NXLOG_I("fs", "uncommitted %s of process %lu discarded (%s)", is_work ? "work folder" : "journal", static_cast<unsigned long>(pid), name.c_str());
    }
}

uint32_t Volume::create_file(const std::string& path, int64_t size) {
    if (read_only_) return rc::kReadOnlyFileSystem;
    if (size < 0) return rc::kOutOfRange;
    std::lock_guard<std::mutex> lk(p_->mu);
    if (path == "/") return rc::kPathAlreadyExists;
    if (p_->lookup(path).exists) return rc::kPathAlreadyExists;
    if (const uint32_t r = p_->ensure_parents(path)) return r;
    HANDLE h = INVALID_HANDLE_VALUE;
    DWORD err = p_->tried([&]() -> DWORD {
        h = open_host(p_->wpath(path), true, CREATE_NEW);
        return h != INVALID_HANDLE_VALUE ? 0 : last_error();
    });
    if (err) return p_->refused(path, "creating", err);
    if (size) {
        LARGE_INTEGER li;
        li.QuadPart = size;
        err = p_->tried([&]() -> DWORD { return SetFilePointerEx(h, li, nullptr, FILE_BEGIN) && SetEndOfFile(h) ? 0 : last_error(); });
    }
    CloseHandle(h);
    if (err) {
        std::error_code ec;
        stdfs::remove(p_->wpath(path), ec);
        return p_->refused(path, "sizing", err);
    }
    p_->tomb.erase(path);   // harmless when absent; a re-created path is served from the work layer
    p_->changes->settled(path, true);
    return 0;
}

uint32_t Volume::delete_file(const std::string& path) {
    if (read_only_) return rc::kReadOnlyFileSystem;
    std::lock_guard<std::mutex> lk(p_->mu);
    const Impl::Found f = p_->lookup(path);
    if (!f.exists || f.is_dir) return rc::kPathNotFound;
    p_->remove_work(path);
    if (p_->committed_visible(path)) p_->tomb.insert(path);
    return 0;
}

uint32_t Volume::create_dir(const std::string& path) {
    if (read_only_) return rc::kReadOnlyFileSystem;
    std::lock_guard<std::mutex> lk(p_->mu);
    if (path == "/" || p_->lookup(path).exists) return rc::kPathAlreadyExists;
    if (const uint32_t r = p_->ensure_parents(path)) return r;
    if (const DWORD err = p_->make_work_dirs(path)) return p_->refused(path, "making the folder", err);
    p_->changes->settled(path, true);
    return 0;
}

uint32_t Volume::delete_dir(const std::string& path) {
    if (read_only_) return rc::kReadOnlyFileSystem;
    std::lock_guard<std::mutex> lk(p_->mu);
    const Impl::Found f = p_->lookup(path);
    if (path == "/" || !f.exists || !f.is_dir) return rc::kPathNotFound;
    std::vector<DirItem> items;
    p_->list(path, &items);
    if (!items.empty()) return rc::kDirectoryNotEmpty;
    p_->remove_work(path);
    if (p_->committed_visible(path)) p_->tomb.insert(path);
    return 0;
}

uint32_t Volume::delete_dir_recursive(const std::string& path) {
    if (read_only_) return rc::kReadOnlyFileSystem;
    std::lock_guard<std::mutex> lk(p_->mu);
    const Impl::Found f = p_->lookup(path);
    if (path == "/" || !f.exists || !f.is_dir) return rc::kPathNotFound;
    p_->remove_work(path);
    if (p_->committed_visible(path)) p_->tomb.insert(path);
    // work-layer tombstones below a re-created directory no longer apply
    for (auto it = p_->tomb.begin(); it != p_->tomb.end();)
        it = (it->size() > path.size() && it->compare(0, path.size(), path) == 0 && (*it)[path.size()] == '/') ? p_->tomb.erase(it) : std::next(it);
    return 0;
}

uint32_t Volume::clean_dir_recursive(const std::string& path) {
    if (read_only_) return rc::kReadOnlyFileSystem;
    std::vector<DirItem> items;
    {
        std::lock_guard<std::mutex> lk(p_->mu);
        if (const uint32_t r = p_->list(path, &items)) return r;
    }
    for (const DirItem& it : items) {
        const std::string child = (path == "/" ? "" : path) + "/" + it.name;
        const uint32_t r = it.is_dir ? delete_dir_recursive(child) : delete_file(child);
        if (r) return r;
    }
    return 0;
}

uint32_t Volume::rename_file(const std::string& from, const std::string& to) {
    if (read_only_) return rc::kReadOnlyFileSystem;
    std::lock_guard<std::mutex> lk(p_->mu);
    const Impl::Found a = p_->lookup(from);
    if (!a.exists || a.is_dir) return rc::kPathNotFound;
    if (from == to) return 0;
    if (p_->lookup(to).exists) return rc::kPathAlreadyExists;
    if (const uint32_t r = p_->ensure_parents(to)) return r;
    if (const uint32_t r = p_->materialize_file(from)) return r;
    if (const uint32_t r = p_->rename_work(from, to)) return r;
    if (p_->committed_visible(from)) p_->tomb.insert(from);
    return 0;
}

uint32_t Volume::rename_dir(const std::string& from, const std::string& to) {
    if (read_only_) return rc::kReadOnlyFileSystem;
    std::lock_guard<std::mutex> lk(p_->mu);
    const Impl::Found a = p_->lookup(from);
    if (from == "/" || !a.exists || !a.is_dir) return rc::kPathNotFound;
    if (from == to) return 0;
    if (to.size() > from.size() && to.compare(0, from.size(), from) == 0 && to[from.size()] == '/') return rc::kInvalidArgument;   // into itself
    if (p_->lookup(to).exists) return rc::kPathAlreadyExists;
    if (const uint32_t r = p_->ensure_parents(to)) return r;
    if (const uint32_t r = p_->materialize_tree(from)) return r;
    if (const uint32_t r = p_->rename_work(from, to)) return r;
    if (p_->committed_visible(from)) p_->tomb.insert(from);
    return 0;
}

uint32_t Volume::entry_type(const std::string& path, uint32_t* type) {
    std::lock_guard<std::mutex> lk(p_->mu);
    const Impl::Found f = p_->lookup(path);
    if (!f.exists) return rc::kPathNotFound;
    *type = f.is_dir ? 0 : 1;
    return 0;
}

uint32_t Volume::open_file(const std::string& path, uint32_t mode, std::shared_ptr<VFile>* out) {
    std::lock_guard<std::mutex> lk(p_->mu);
    const Impl::Found f = p_->lookup(path);
    if (!f.exists || f.is_dir) return rc::kPathNotFound;
    const bool write = (mode & (kModeWrite | kModeAppend)) != 0;
    if (write && read_only_) return rc::kReadOnlyFileSystem;
    stdfs::path host = f.host;
    if (write) {
        if (const uint32_t r = p_->materialize_file(path)) return r;
        host = p_->wpath(path);
    }
    // The file is there (lookup found it). Another program can hold it for a moment (antivirus scanning it, OneDrive or Steam Cloud
    // syncing it, a cloud-only file being downloaded): try again for up to 2 s before failing. The failure is still "not found"
    // (0x202), the one open result the game handles (it then creates the file afresh); another result could stop the game in the SDK's
    // fs abort, which it never turns off.
    // For a save that failure is said on screen: the game goes on as if the file had never been there, and its next save replaces it.
    HANDLE h = INVALID_HANDLE_VALUE;
    const DWORD err = retry_held([&]() -> DWORD {
        h = open_host(host, write, OPEN_EXISTING);
        return h != INVALID_HANDLE_VALUE ? 0 : last_error();
    }, 2000);
    if (err) {
        const bool gone = err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND;
        NXLOG_W("fs", "opening %s %s failed (Windows error %lu)%s", path.c_str(), write ? "for writing" : "for reading", static_cast<unsigned long>(err),
                is_held(err) ? ": it could not be opened for 2 s (another program holding it?)" : "");
        if (journal_ && !gone) {
            if (write) p_->refused(path, "opening", err);
            else notice(kNoticeUnread, "A save file could not be read: " + host_error_text(err) +
                                           ". Don't save now, it could be replaced. Quit, fix this and start the game again.");
        }
        return rc::kPathNotFound;
    }
    if (write) p_->changes->settled(path, false);
    *out = std::make_shared<HostFile>(h, mode, path, write && p_->journal ? p_->changes : nullptr);
    return 0;
}

uint32_t Volume::list_dir(const std::string& path, std::vector<DirItem>* out) {
    std::lock_guard<std::mutex> lk(p_->mu);
    return p_->list(path, out);
}

uint32_t Volume::file_times(const std::string& path, FileTimes* out) {
    std::lock_guard<std::mutex> lk(p_->mu);
    const Impl::Found f = p_->lookup(path);
    if (!f.exists) return rc::kPathNotFound;
    WIN32_FILE_ATTRIBUTE_DATA d;
    if (!GetFileAttributesExW(f.host.c_str(), GetFileExInfoStandard, &d)) return rc::kGenericFailure;
    auto posix = [](const FILETIME& ft) {
        const uint64_t t = (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
        return static_cast<int64_t>(t / 10000000ull) - 11644473600ll;
    };
    out->created = posix(d.ftCreationTime);
    out->modified = posix(d.ftLastWriteTime);
    out->accessed = posix(d.ftLastAccessTime);
    out->valid = true;
    return 0;
}

uint64_t Volume::used_bytes() {
    std::lock_guard<std::mutex> lk(p_->mu);
    return p_->used("/");
}

int Volume::move_pending(const std::string& from, const std::string& to) {
    if (!journal_ || read_only_) return 0;
    if (from == "/" || to == "/" || from == to) return -1;
    auto inside = [](const std::string& path, const std::string& dir) {   // `path` is `dir` or below it
        return path.compare(0, dir.size(), dir) == 0 && (path.size() == dir.size() || path[dir.size()] == '/');
    };
    if (inside(to, from) || inside(from, to)) return -1;
    Impl& s = *p_;
    std::lock_guard<std::mutex> lk(s.mu);
    std::error_code ec;
    s.changes->changed();
    const stdfs::path wf = s.wpath(from), wt = s.wpath(to);
    // `to` starts from its committed state
    stdfs::remove_all(wt, ec);
    for (auto it = s.tomb.begin(); it != s.tomb.end();) it = inside(*it, to) ? s.tomb.erase(it) : std::next(it);
    // Files written below `from`, one by one: a file the game still holds open can be renamed (open_host shares delete) and its handle
    // keeps writing into the new place; the folder holding it cannot be renamed. All or nothing: a rename that fails puts the ones done
    // back, so on -1 every change is still pending under `from`.
    std::vector<stdfs::path> files, dirs;
    if (stdfs::exists(wf, ec)) {
        for (stdfs::recursive_directory_iterator it(wf, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code e2;
            (it->is_directory(e2) ? dirs : files).push_back(stdfs::relative(it->path(), wf, e2));
        }
        if (ec) return -1;
    }
    stdfs::create_directories(wt, ec);
    for (const stdfs::path& d : dirs) stdfs::create_directories(wt / d, ec);
    for (size_t i = 0; i < files.size(); ++i) {
        std::error_code e2;
        stdfs::rename(wf / files[i], wt / files[i], e2);
        if (e2) {
            NXLOG_E("fs", "moving the pending %s/%s to %s failed: %s", from.c_str(), to_u8(files[i]).c_str(), to.c_str(), e2.message().c_str());
            bool back = true;
            for (size_t j = 0; j < i; ++j) {
                std::error_code e3;
                stdfs::rename(wt / files[j], wf / files[j], e3);
                if (e3) {
                    back = false;
                    NXLOG_E("fs", "putting the pending %s/%s back failed: %s (it stays below %s)", from.c_str(), to_u8(files[j]).c_str(), e3.message().c_str(), to.c_str());
                }
            }
            if (back) stdfs::remove_all(wt, ec);   // a file that did not go back is kept rather than lost
            return -1;
        }
    }
    // deletions below `from` become deletions below `to`
    int n = static_cast<int>(files.size());
    std::vector<std::string> moved_tombs;
    for (auto it = s.tomb.begin(); it != s.tomb.end();) {
        if (inside(*it, from)) {
            moved_tombs.push_back(to + it->substr(from.size()));
            it = s.tomb.erase(it);
        } else {
            ++it;
        }
    }
    for (const std::string& t : moved_tombs)
        if (s.committed_visible(t)) s.tomb.insert(t);
    n += static_cast<int>(moved_tombs.size());
    stdfs::remove_all(wf, ec);   // only folders are left: `from` reads its committed state again
    return n;
}

uint32_t Volume::commit() {
    if (!p_->journal) return 0;
    if (read_only_) return 0;
    Impl& s = *p_;
    std::lock_guard<std::mutex> lk(s.mu);
    RootLock lock(to_u8(s.root));
    std::error_code ec;
    // A change since the last commit failed: this save is not whole, so nothing of it may be committed. Its half written files go first:
    // when start_work could not copy, an earlier commit finished below still has files in this work folder.
    std::map<std::string, bool> bad;
    {
        std::lock_guard<std::mutex> clk(s.changes->mu);
        bad.swap(s.changes->bad);
        s.changes->redo = false;
    }
    for (const auto& [path, torn] : bad)
        if (torn) stdfs::remove(s.wpath(path), ec);
    // A decided commit that is not finished (this mount's apply failed, or a crashed process's was kept at start) would be replaced by
    // this one's marker and the rest of it lost: it is run once more first. Its deletions are then done, so they leave the tombstones
    // (otherwise this commit's D lines would delete the files it moved in). If it fails again, this commit goes ahead as before.
    if (stdfs::exists(s.marker, ec)) {
        std::set<std::string> its_d;
        {
            std::ifstream in(s.marker, std::ios::binary);
            std::string line;
            while (std::getline(in, line)) {
                while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
                if (line.size() > 2 && line[0] == 'D') its_d.insert("/" + line.substr(2));
            }
        }
        if (apply_marker(s.marker) >= 0) {
            for (const std::string& t : its_d) s.tomb.erase(t);
            s.failed_tombs.clear();
            NXLOG_I("fs", "commit %s: an earlier decided commit is finished now", to_u8(s.root).c_str());
        } else {
            NXLOG_E("fs", "commit %s: an earlier decided commit still can't be finished; this commit replaces it", to_u8(s.root).c_str());
        }
    } else if (!s.failed_tombs.empty()) {      // another mount (or the next start) finished it
        for (const std::string& t : s.failed_tombs) s.tomb.erase(t);
        s.failed_tombs.clear();
    }
    if (!bad.empty()) {
        NXLOG_E("fs", "commit %s: %d change(s) failed since the last commit (first: %s): not committed, the save stays as it was",
                to_u8(s.root).c_str(), static_cast<int>(bad.size()), bad.begin()->first.c_str());
        s.tomb = s.failed_tombs;
        s.start_work();
        return rc::kGenericFailure;
    }
    if (s.tomb.empty() && !stdfs::exists(s.work, ec)) return 0;

    // Phase 1: flush the changed files, write the change list, make it the decided marker with one rename.
    std::string body = "W " + to_u8(s.work) + "\nR " + to_u8(s.root) + "\n";
    for (const std::string& t : s.tomb) body += "D " + rel_of(t) + "\n";
    int changes = static_cast<int>(s.tomb.size());
    std::vector<std::string> files, dirs;
    const bool have_work = stdfs::exists(s.work, ec);     // missing: nothing written; an error reading it fails the commit below
    for (stdfs::recursive_directory_iterator it = have_work ? stdfs::recursive_directory_iterator(s.work, ec) : stdfs::recursive_directory_iterator(), end;
         !ec && it != end; it.increment(ec)) {
        std::error_code e2;
        const std::string rel = to_u8(stdfs::relative(it->path(), s.work, e2));
        if (e2 || rel.empty()) {
            ec = e2 ? e2 : std::make_error_code(std::errc::invalid_argument);
            break;
        }
        std::string g = rel;
        std::replace(g.begin(), g.end(), '\\', '/');
        if (it->is_directory(e2)) {
            dirs.push_back(g);
        } else {
            files.push_back(g);
            if (!flush_to_disk(it->path())) {
                ec = std::error_code(static_cast<int>(GetLastError()), std::system_category());
                break;
            }
        }
    }
    // A scan that stopped early (a path too long, a folder that can't be read) would leave files out of the commit, and the work
    // folder is removed after it: nothing is decided then, and the changes stay for the next commit. The same for a changed file that
    // could not be written to disk: a decided commit would move a file whose data may not be there after a power cut.
    if (ec) {
        NXLOG_E("fs", "commit %s: the changed files could not all be listed and written to disk (%s): not committed", to_u8(s.root).c_str(),
                ec.message().c_str());
        notice_not_saved(static_cast<DWORD>(ec.value()));
        return rc::kGenericFailure;
    }
    for (const std::string& d : dirs) body += "M " + d + "\n";
    for (const std::string& f : files) body += "F " + f + "\n";
    changes += static_cast<int>(dirs.size() + files.size());
    DWORD err = retry_held([&]() -> DWORD {
        HANDLE h = open_host(s.journal_file, true, CREATE_ALWAYS);
        if (h == INVALID_HANDLE_VALUE) return last_error();
        DWORD n = 0;
        DWORD e = WriteFile(h, body.data(), static_cast<DWORD>(body.size()), &n, nullptr) ? (n == body.size() ? 0 : ERROR_DISK_FULL) : last_error();
        if (!e && !flush_handle(h)) e = last_error();
        CloseHandle(h);
        return e;
    });
    if (err) {
        NXLOG_E("fs", "commit %s: the change list could not be written to disk (error %lu): not committed", to_u8(s.root).c_str(),
                static_cast<unsigned long>(err));
        std::error_code rm;
        stdfs::remove(s.journal_file, rm);
        notice_not_saved(err);
        return rc::kGenericFailure;
    }
    // An antivirus or sync program can hold the file just written for a moment: the rename is tried for about 1 s, and once more when
    // the save is unmounted (~Volume).
    err = retry_held([&]() -> DWORD {
        return MoveFileExW(s.journal_file.c_str(), s.marker.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) ? 0 : last_error();
    });
    if (err) {
        NXLOG_E("fs", "commit %s: the change list could not be renamed (error %lu): not committed", to_u8(s.root).c_str(), static_cast<unsigned long>(err));
        s.keep_for_redo();
        notice_not_saved(err);
        return rc::kGenericFailure;
    }
    if (g_crash_point == 1) return rc::kGenericFailure;   // decided, nothing applied

    // Phase 2: apply. A crash in here is repaired by the next recover().
    int applied = apply_marker(s.marker, g_crash_point >= 2 ? g_crash_point - 1 : 0);   // tests: stop after point - 1 steps
    if (g_crash_point >= 2) return rc::kGenericFailure;
    for (int i = 0; applied < 0 && i < 4; ++i) {   // a file held for a moment
        Sleep(250);
        applied = apply_marker(s.marker);
    }
    if (applied < 0) {
        s.failed_tombs = s.tomb;      // the next commit runs the marker again first
        s.start_work();
        notice(kNoticeUnfinished, "The save is not finished: some save files could not be replaced (antivirus, cloud backup or a read-only file). "
                                  "The next save or start of the game tries again.");
        return rc::kGenericFailure;
    }
    s.tomb.clear();
    s.failed_tombs.clear();
    stdfs::remove_all(s.work, ec);
    stdfs::create_directories(s.work, ec);
    g_notice_until[kNoticeNotSaved] = g_notice_until[kNoticeUnfinished] = 0;
    NXLOG_I("fs", "commit %s: %d changes", to_u8(s.root).c_str(), changes);
    return 0;
}

}  // namespace nxrt::services::fs
