// SPDX-License-Identifier: GPL-3.0-or-later
// Host-folder volumes for fsp-srv; see fs_volume.h for the model. The journal idea (committed folder, copy-on-write work folder,
// tombstones, commit decided by one rename) is from smo-recomp runtime/fs/nnfs.c (GPL-3.0); the code is new.
// Host access goes through nxrt::os (positional file I/O with UTF-8 paths, flush, durable rename, file times, process liveness, a named
// lock per save folder), so this file builds on Windows and Linux. Linux difference: the volume of a direct folder (the RomFS dump, a
// mod folder) resolves a name that has no exact match ignoring ASCII case, as the Windows file system would (resolve_ci); journalled
// save data keeps exact names.
#define _SILENCE_CXX20_U8PATH_DEPRECATION_WARNING
#include "fs_volume.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>

#include "nxrt/log.h"
#include "nxrt/memory.h"
#include "nxrt/mod_notice.h"
#include "nxrt/os/file.h"
#include "nxrt/os/proc.h"
#include "nxrt/os/time.h"
#include "nxrt/write_watch.h"

namespace stdfs = std::filesystem;

namespace nxrt::services::fs {

namespace {

std::atomic<int> g_crash_point{0};
std::atomic<uint64_t> g_copy_number{0};

// A scanner can keep a discarded scratch file open past unmount. Only retry files this process
// has finished with: a concurrent read-only mount can run recovery while a copy is in progress.
std::mutex g_scratch_mu;
std::vector<stdfs::path> g_scratch_leftovers;
void cleanup_scratch(const stdfs::path& discard = {}, bool held_for_test = false) {
    std::lock_guard<std::mutex> lk(g_scratch_mu);
    if (!discard.empty()) g_scratch_leftovers.push_back(discard);
    if (held_for_test) return;
    std::erase_if(g_scratch_leftovers, [](const auto& file) {
        std::error_code ec;
        stdfs::remove(file, ec);
        return !ec;
    });
}

// Match only .copy.<pid>.<number>, never another save with a similar name.
bool dead_scratch(const std::string& tail) {
    if (!tail.starts_with(".copy.")) return false;
    const char* end = tail.data() + tail.size();
    uint32_t pid = 0;
    const auto owner = std::from_chars(tail.data() + 6, end, pid);
    if (owner.ec != std::errc{} || !pid || owner.ptr == end || *owner.ptr != '.') return false;
    uint64_t n;
    const auto number = std::from_chars(owner.ptr + 1, end, n);
    return number.ec == std::errc{} && number.ptr == end && pid != os::process_id() && !os::process_alive(pid);
}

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

// Give sync tools and virus scanners a short chance to release a save.
// Other volumes (RomFS, mods and SD) keep their ordinary I/O behavior.
template <class Op>
bool try_save(bool journal, Op op) {
    if (op()) return true;
    if (!journal) return false;
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    do {
        os::sleep_for_ms(25);
        if (op()) return true;
    } while (std::chrono::steady_clock::now() < end);
    return false;
}

enum Notice { NotSaved, Unreadable, Unfinished };
std::atomic<int64_t> next_notice[3]{};
void notice(Notice kind) {
    using namespace std::chrono;
    const auto now = duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
    auto until = next_notice[kind].load();
    if (now < until || !next_notice[kind].compare_exchange_strong(until, now + 10000)) return;
    const char* text = kind == Unreadable ? "A save file could not be read. Check file access before saving." :
                       kind == Unfinished ? "A save is still pending. Close any programs using the save folder and restart to retry." :
                       "Could not save. Check free disk space and access to the save folder, then save again.";
    modnotice::post(modnotice::kHostOwner, kind == Unreadable ? modnotice::kLevelWarning : modnotice::kLevelError, text);
}

// Files can outlive their mount. A fresh open can resolve a failed open,
// but only a complete replacement can resolve a partial write.
struct Changes {
    std::mutex mu;
    std::map<std::string, bool> failed;
    std::atomic<bool> retry_on_close{false};
    uint64_t generation = 0;
    // A failed handle can refer to a file renamed before or after the error.
    // Reusing its original name cannot prove that those bytes are gone.
    bool torn_write = false;

    uint32_t refuse(const std::string& path, const char* operation, bool partial = false) {
        retry_on_close = false;
        failed[path] |= partial;
        NXLOG_E("fs", "save data: %s failed for %s", operation, path.c_str());
        notice(NotSaved);
        return rc::kGenericFailure;
    }
    void resolved(const std::string& path, bool replaced) {
        retry_on_close = false;
        auto it = failed.find(path);
        if (it != failed.end() && (replaced || !it->second)) failed.erase(it);
    }
};

// A volume may be re-opened as soon as its last strong reference goes away.
// Serialize that open with the last attempt to publish a pending journal.
std::mutex mount_mu;

// Positioned I/O on an os file (several threads may call it at once).
class HostFile final : public VFile {
public:
    HostFile(os::File* f, uint32_t mode, const std::string& path, std::shared_ptr<Changes> changes, bool save)
        : f_(f), mode_(mode), path_(path), changes_(std::move(changes)),
          generation_(changes_ ? changes_->generation : 0), save_(save) {}
    ~HostFile() override { os::file_close(f_); }
    uint32_t read(int64_t offset, void* dst, uint64_t size, uint64_t* got) override {
        *got = 0;
        if (offset < 0) return rc::kOutOfRange;
        if (!(mode_ & kModeRead)) return rc::kReadNotPermitted;
        mem::heap_touch(reinterpret_cast<uint64_t>(dst), size);   // [memory] heap_lazy_commit: the read fails on uncommitted pages
        const mem::ww::OsWriteScope ws(static_cast<uint8_t*>(dst), size);   // the read fails on a page the write tracker made read-only
        size_t n = 0;
        const bool ok = os::file_try_read_at(f_, static_cast<uint64_t>(offset), dst, size, &n);   // short at the end of the file
        if (!ok && save_) notice(Unreadable);
        *got = n;
        return ok ? 0 : rc::kGenericFailure;
    }
    uint32_t write(int64_t offset, const void* src, uint64_t size) override {
        if (offset < 0) return rc::kOutOfRange;
        if (!(mode_ & kModeWrite)) return rc::kWriteNotPermitted;
        int64_t cur = 0;
        get_size(&cur);
        if (static_cast<uint64_t>(offset) + size > static_cast<uint64_t>(cur) && !(mode_ & kModeAppend)) return rc::kNoAppend;
        mem::heap_touch(reinterpret_cast<uint64_t>(src), size);   // [memory] heap_lazy_commit: the write fails on uncommitted pages
        const mem::ww::OsReadScope rs(static_cast<const uint8_t*>(src), size);   // the write fails on a page the write tracker guarded (a deferred GPU result)
        return change("write", [&] { return os::file_write_at(f_, static_cast<uint64_t>(offset), src, size) == size; });
    }
    uint32_t flush() override { return (mode_ & kModeWrite) ? change("flush", [&] { return os::file_flush(f_); }) : 0; }
    uint32_t set_size(int64_t size) override {
        if (!(mode_ & kModeWrite)) return rc::kWriteNotPermitted;
        if (size < 0) return rc::kOutOfRange;
        std::lock_guard<std::mutex> lk(size_mu_);
        return change("resize", [&] { return os::file_resize(f_, static_cast<uint64_t>(size)); });
    }
    uint32_t get_size(int64_t* size) override {
        uint64_t n = 0;
        if (!os::file_size(f_, &n)) return rc::kGenericFailure;
        *size = static_cast<int64_t>(n);
        return 0;
    }

private:
    os::File* f_;
    uint32_t mode_;
    std::mutex size_mu_;
    std::string path_;
    std::shared_ptr<Changes> changes_;
    const uint64_t generation_;
    bool save_;

    template <class Op>
    uint32_t change(const char* operation, Op op) {
        if (!changes_) return op() ? 0 : rc::kGenericFailure;
        // Commit must not scan a partially written file while its retry is in flight.
        std::lock_guard<std::mutex> lock(changes_->mu);
        // An old handle now points at discarded work, a replay file, or an
        // installed save. Require the caller to reopen it for copy-on-write.
        if (generation_ != changes_->generation) return rc::kGenericFailure;
        changes_->retry_on_close = false;
        if (try_save(true, op)) return 0;
        changes_->torn_write = true;
        return changes_->refuse(path_, operation, true);
    }
};

// An existing host file, for reading or for reading and writing.
os::File* open_host(const stdfs::path& p, bool write) {
    return write ? os::file_open_rw_existing(to_u8(p)) : os::file_open_read(to_u8(p));
}

// Writes a file's data out of the OS cache (before a commit is decided). False, with *err, only when the flush itself fails (a write
// error). A file that can't be opened for it (held by a backup or sync tool without write sharing, a read-only copy) and a file system
// without the call (os::SyncResult::Ok covers it: some network and virtual drives) pass, as before: a commit is not refused for them.
bool flush_to_disk(const stdfs::path& p, unsigned long* err) {
    const os::SyncResult r = os::file_sync_path(to_u8(p), err);
    if (r == os::SyncResult::NotOpened)
        NXLOG_W("fs", "commit: %s could not be opened to write it to disk (error %lu); committed from the cache", to_u8(p).c_str(), *err);
    return r != os::SyncResult::Failed;
}

// A lock shared by every process that opens the same save folder: commit and recovery do not interleave.
class RootLock {
public:
    explicit RootLock(const std::string& root) {
        size_t h = std::hash<std::string>{}(root);
        char name[64];
        std::snprintf(name, sizeof name, "save_%016llx", static_cast<unsigned long long>(h));
        lock_ = os::named_lock_acquire(name);
    }
    ~RootLock() { os::named_lock_release(lock_); }
    RootLock(const RootLock&) = delete;
    RootLock& operator=(const RootLock&) = delete;

private:
    os::NamedLock* lock_ = nullptr;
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
    if (ok && in.bad()) *ok = false;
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
    if (mp.work.empty() || mp.root.empty()) return -1;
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
    bool failed = false;   // the remaining steps can still make progress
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
    return ec ? -1 : n;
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

// ---- Volume ----------------------------------------------------------------------------------------------------------------------

namespace {

// The host path of `rel` under `root` ("a/b/c"). Windows names ignore case, a Linux folder does not: a component with no exact match
// takes the entry of its folder that matches ignoring ASCII case (the first in directory order when several do), so a request spelled
// differently from the dump still finds the file. The components after the first one without even a case match are kept as given (a
// file about to be created). Windows: the plain join, the file system does it.
stdfs::path resolve_ci(const stdfs::path& root, const std::string& rel) {
    stdfs::path exact = root / u8(rel);
#ifdef _WIN32
    return exact;
#else
    std::error_code ec;
    if (rel.empty() || stdfs::exists(exact, ec)) return exact;
    auto lower = [](std::string x) {
        for (char& c : x)
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 32);
        return x;
    };
    stdfs::path cur = root;
    size_t i = 0;
    bool matching = true;
    while (i < rel.size()) {
        size_t j = rel.find('/', i);
        if (j == std::string::npos) j = rel.size();
        const std::string part = rel.substr(i, j - i);
        i = j + 1;
        if (part.empty()) continue;
        stdfs::path next = cur / u8(part);
        if (matching && !stdfs::exists(next, ec)) {
            matching = false;
            const std::string want = lower(part);
            for (stdfs::directory_iterator it(cur, ec), end; !ec && it != end; it.increment(ec)) {
                if (lower(to_u8(it->path().filename())) == want) {
                    next = it->path();
                    matching = true;
                    break;
                }
            }
        }
        cur = std::move(next);
    }
    return cur;
#endif
}

}  // namespace

struct Volume::Impl {
    stdfs::path root, work, marker, journal_file;
    std::shared_ptr<Changes> changes = std::make_shared<Changes>();
    std::mutex& mu = changes->mu;
    // Files still awaiting replay are a read-only part of the committed view.
    // Only an explicit write may copy one into the next transaction.
    stdfs::path replay_work;
    std::set<std::string> pending_deletes, pending_entries;
    std::set<std::string> tomb;   // committed paths deleted since the last commit (journalled volumes)
    bool journal = false, ro = false, ok = false;
    bool fail_next_copy = false;
    unsigned busy_removals = 0;
    std::function<void(const std::string&)> after_copy;

    uint32_t refuse(const std::string& path, const char* op, bool partial = false) {
        return journal ? changes->refuse(path, op, partial) : rc::kGenericFailure;
    }

    // Never edit a folder still needed for replay. When a failed write is
    // locked, leave it outside the next commit even if removal fails.
    bool fresh_work() {
        std::error_code ec;
        const bool pending = stdfs::exists(marker, ec);
        if (ec) return false;
        clear_replay();
        if (pending) {
            const auto lines = marker_lines(marker);
            replay_work = marker_paths(marker, lines).work;
            if (replay_work.empty()) return false;
            for (const auto& line : lines) {
                if (line.starts_with("D ")) pending_deletes.insert("/" + line.substr(2));
                if (line.starts_with("F ") || line.starts_with("M ")) pending_entries.insert("/" + line.substr(2));
            }
        }
        if (!work.empty() && work.filename() != replay_work.filename()) stdfs::remove_all(work, ec);
        auto next = u8(to_u8(root) + ".work." + std::to_string(os::process_id()));
        while (next.filename() == replay_work.filename() || stdfs::exists(next, ec)) {
            next = u8(to_u8(root) + ".work." + std::to_string(os::process_id()) + "." + std::to_string(++g_copy_number));
        }
        if (ec || !stdfs::create_directory(next, ec)) return false;
        work = next;
        return true;
    }

    void clear_replay() {
        replay_work.clear();
        pending_deletes.clear();
        pending_entries.clear();
    }

    // A different mount may have finished this marker since the last call.
    bool replay_pending() const {
        if (replay_work.empty()) return false;
        std::error_code ec;
        return stdfs::exists(marker, ec) || ec;
    }

    bool direct() const { return !journal; }
    stdfs::path cpath(const std::string& path) const {
        const auto rel = u8(rel_of(path));
        if (pending_entries.count(path) && replay_pending()) {
            std::error_code ec;
            if (stdfs::exists(replay_work / rel, ec) || ec) return replay_work / rel;
        }
        return root / rel;
    }
    stdfs::path wpath(const std::string& path) const {
        if (journal) return work / u8(rel_of(path));
        return resolve_ci(root, rel_of(path));
    }

    // The committed layer shows `path` unless it or one of its parents was deleted since the last commit.
    bool committed_visible(const std::string& path) const {
        if (!journal) return false;   // direct volumes have one layer (wpath == cpath)
        const bool pending = replay_pending();
        const bool installed = pending && pending_entries.count(path);
        for (size_t i = 1; i <= path.size(); ++i) {
            if (i != path.size() && path[i] != '/') continue;
            const auto prefix = path.substr(0, i);
            if (tomb.count(prefix) || (pending && !installed && pending_deletes.count(prefix))) return false;
        }
        if (installed) return true;  // includes new files not yet moved to root
        std::error_code ec;
        return stdfs::exists(root / u8(rel_of(path)), ec);
    }

    struct Found {
        bool exists = false, is_dir = false, in_work = false;
        stdfs::path host;
    };
    Found lookup(const std::string& path) const {
        Found f;
        if (journal && !ok) return f;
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

    // The parents of `path` exist as directories (in some layer); creates them in the work layer.
    uint32_t ensure_parents(const std::string& path) {
        const std::string par = parent_of(path);
        const Found f = lookup(par);
        if (!f.exists || !f.is_dir) return rc::kPathNotFound;
        std::error_code ec;
        if (!try_save(journal, [&] { stdfs::create_directories(wpath(par), ec); return !ec; }))
            return refuse(path, "create parent");
        return 0;
    }

    // Makes sure a committed file also exists in the work layer (copy on write).
    uint32_t materialize_file(const std::string& path) {
        std::error_code ec;
        if (!journal || stdfs::exists(wpath(path), ec)) return 0;
        if (!committed_visible(path)) return rc::kPathNotFound;
        if (const uint32_t r = ensure_parents(path)) return r;
        // No work file exists until the whole copy is ready, even if a short write leaves
        // a file that cannot be removed. A marker from a previous commit cannot replay it.
        cleanup_scratch();
        const auto source = cpath(path), dest = wpath(path);
        stdfs::path scratch;
        do {
            scratch = root;
            scratch += ".copy." + std::to_string(os::process_id()) + "." + std::to_string(++g_copy_number);
        } while (stdfs::exists(scratch, ec));
        if (ec) return refuse(path, "prepare copy");
        auto copy = [&](const stdfs::path& to) {
            if (fail_next_copy) {
                fail_next_copy = false;
                std::ofstream(to, std::ios::binary).put('x');
                ec = std::make_error_code(std::errc::no_space_on_device);
            } else {
                try_save(journal, [&] {
                    stdfs::copy_file(source, to, stdfs::copy_options::overwrite_existing, ec);
                    return !ec;
                });
            }
        };
        copy(scratch);
        if (after_copy) after_copy(to_u8(scratch));
        if (ec) {
            cleanup_scratch(scratch, busy_removals != 0);
            busy_removals = 0;
            return refuse(path, "copy");
        }
        // A scanner may share reads and writes but briefly deny renames.
        for (int i = 0; i < 100; ++i) {
            if (i) os::sleep_for_ms(10);
            stdfs::rename(scratch, dest, ec);
            if (!ec) return 0;
        }
        cleanup_scratch(scratch);
        // Fall back to the original direct copy. If it runs out of space and another
        // program also blocks removal for a second, a partial work file can still remain.
        copy(dest);
        if (!ec) return 0;
        for (int i = 0; i < 100; ++i) {
            if (i) os::sleep_for_ms(10);
            if (busy_removals) { --busy_removals; continue; }   // tests
            stdfs::remove(dest, ec);
            if (!ec) break;
        }
        return refuse(path, "copy", !!ec);
    }

    // Copies the visible committed subtree under `path` into the work layer (before a directory rename).
    uint32_t materialize_tree(const std::string& path) {
        std::vector<DirItem> items;
        if (const uint32_t r = list(path, &items)) return r;
        std::error_code ec;
        if (!try_save(journal, [&] { stdfs::create_directories(wpath(path), ec); return !ec; }))
            return refuse(path, "create folder");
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
                if (committed && (m.count(d.name) || tomb.count(child))) continue;
                if (committed && !replay_work.empty() && !committed_visible(child)) continue;
                std::error_code e2;
                d.is_dir = it->is_directory(e2);
                d.size = d.is_dir ? 0 : static_cast<int64_t>(it->file_size(e2));
                m[d.name] = d;
            }
        };
        if (stdfs::exists(wpath(path), ec)) scan(wpath(path), false);
        if (journal && committed_visible(path)) {
            const auto rel = u8(rel_of(path));
            if (replay_pending()) scan(replay_work / rel, true);
            scan(root / rel, true);
        }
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
    std::unique_lock<std::mutex> mount(mount_mu, std::defer_lock);
    if (journal) mount.lock();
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
        stdfs::create_directories(s.root, ec);
        recover(root);
        s.marker = u8(root + ".commit");
        s.journal_file = u8(root + ".journal." + std::to_string(os::process_id()));
        s.ok = stdfs::is_directory(s.root, ec) && s.fresh_work();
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
    std::lock_guard<std::mutex> mount(mount_mu);
    if (p_->changes->retry_on_close && commit_impl(false, true) == 0)
        modnotice::post(modnotice::kHostOwner, modnotice::kLevelSuccess, "Save completed on retry.");
    std::lock_guard<std::mutex> lock(p_->mu);
    ++p_->changes->generation;
    cleanup_scratch();
    std::error_code ec;
    const bool pending = stdfs::exists(p_->marker, ec);
    const auto kept = pending ? marker_work(p_->marker) : stdfs::path{};
    if (!ec && !p_->work.empty() && (!pending || (!kept.empty() && kept.filename() != p_->work.filename())))
        stdfs::remove_all(p_->work, ec);
}

bool Volume::ok() const { return p_->ok; }

bool Volume::prepare_slot_write() {
    Impl& s = *p_;
    std::lock_guard<std::mutex> lock(s.mu);
    if (s.replay_work.empty()) return s.ok;
    // The path hook may replace a staging directory directly on disk.
    // Finish any older moves into that directory before it is reused.
    RootLock root_lock(to_u8(s.root));
    if (s.replay_pending() && apply_marker(s.marker) < 0) {
        notice(Unfinished);
        return false;
    }
    s.clear_replay();
    return s.ok;
}

void Volume::set_crash_point_for_tests(int point) { g_crash_point = point; }

void Volume::fail_next_copy_for_tests(unsigned busy_removals) {
    p_->fail_next_copy = true;
    p_->busy_removals = busy_removals;
}
void Volume::after_copy_for_tests(std::function<void(const std::string&)> hook) { p_->after_copy = std::move(hook); }

void Volume::recover(const std::string& root_s) {
    const stdfs::path root = u8(root_s);
    RootLock lock(root_s);
    std::error_code ec;
    const auto marker = u8(root_s + ".commit");
    const bool pending = stdfs::exists(marker, ec);
    if (ec) return;   // cannot rule out a marker that still owns a work folder
    if (pending) {
        const int n = apply_marker(marker);
        if (n < 0) {
            // The rest of the decided commit is in the work folder its marker names: that folder is kept (the leftovers of other
            // processes are still cleaned below), and the next start runs the marker again.
            notice(Unfinished);
            NXLOG_E("fs", "a commit of %s was interrupted after it was decided and could not be finished now: it is kept for the next start",
                    root_s.c_str());
        } else
            NXLOG_W("fs", "a commit of %s was interrupted after it was decided: finished now (%d changes)", root_s.c_str(), n);
    }
    cleanup_scratch();
    // Work folders, journals and scratch copies of processes that no longer run.
    const stdfs::path dir = root.parent_path();
    const std::string stem = to_u8(root.filename());
    const bool replay = stdfs::exists(marker, ec);
    if (ec) return;
    const auto kept = replay ? marker_work(marker) : stdfs::path{};
    if (replay && kept.empty()) return;
    for (stdfs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = to_u8(it->path().filename());
        if (name.compare(0, stem.size(), stem) != 0) continue;
        const std::string tail = name.substr(stem.size());
        if (dead_scratch(tail)) {
            std::error_code e2;
            if (stdfs::is_regular_file(it->path(), e2)) stdfs::remove(it->path(), e2);
            continue;
        }
        const bool is_work = tail.rfind(".work.", 0) == 0, is_journal = tail.rfind(".journal.", 0) == 0;
        if (!is_work && !is_journal) continue;
        const uint32_t pid = static_cast<uint32_t>(std::strtoul(tail.c_str() + (is_work ? 6 : 9), nullptr, 10));
        if (!pid || pid == os::process_id() || os::process_alive(pid)) continue;
        if (is_work && kept.filename() == it->path().filename()) continue;   // a kept commit's files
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
    os::File* h = nullptr;
    if (!try_save(p_->journal, [&] { return (h = os::file_open_rw_new(to_u8(p_->wpath(path)))) != nullptr; }))
        return p_->refuse(path, "create");
    const bool sized = !size || try_save(p_->journal, [&] { return os::file_resize(h, static_cast<uint64_t>(size)); });
    os::file_close(h);
    if (!sized) {
        std::error_code ec;
        stdfs::remove(p_->wpath(path), ec);
        return p_->refuse(path, "resize", true);
    }
    p_->changes->resolved(path, true);
    p_->tomb.erase(path);   // harmless when absent; a re-created path is served from the work layer
    return 0;
}

uint32_t Volume::delete_file(const std::string& path) {
    if (read_only_) return rc::kReadOnlyFileSystem;
    std::lock_guard<std::mutex> lk(p_->mu);
    const Impl::Found f = p_->lookup(path);
    if (!f.exists || f.is_dir) return rc::kPathNotFound;
    std::error_code ec;
    if (!try_save(p_->journal, [&] { stdfs::remove(p_->wpath(path), ec); return !ec; })) p_->refuse(path, "delete", true);
    else p_->changes->resolved(path, true);
    if (p_->committed_visible(path)) p_->tomb.insert(path);
    return 0;
}

uint32_t Volume::create_dir(const std::string& path) {
    if (read_only_) return rc::kReadOnlyFileSystem;
    std::lock_guard<std::mutex> lk(p_->mu);
    if (path == "/" || p_->lookup(path).exists) return rc::kPathAlreadyExists;
    if (const uint32_t r = p_->ensure_parents(path)) return r;
    std::error_code ec;
    if (!try_save(p_->journal, [&] { stdfs::create_directory(p_->wpath(path), ec); return !ec; }))
        return p_->refuse(path, "create directory");
    p_->changes->resolved(path, true);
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
    std::error_code ec;
    if (!try_save(p_->journal, [&] { stdfs::remove(p_->wpath(path), ec); return !ec; })) p_->refuse(path, "delete", true);
    else p_->changes->resolved(path, true);
    if (p_->committed_visible(path)) p_->tomb.insert(path);
    return 0;
}

uint32_t Volume::delete_dir_recursive(const std::string& path) {
    if (read_only_) return rc::kReadOnlyFileSystem;
    std::lock_guard<std::mutex> lk(p_->mu);
    const Impl::Found f = p_->lookup(path);
    if (path == "/" || !f.exists || !f.is_dir) return rc::kPathNotFound;
    std::error_code ec;
    if (!try_save(p_->journal, [&] { stdfs::remove_all(p_->wpath(path), ec); return !ec; })) p_->refuse(path, "delete tree", true);
    else p_->changes->resolved(path, true);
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
    std::error_code ec;
    if (!try_save(p_->journal, [&] { stdfs::rename(p_->wpath(from), p_->wpath(to), ec); return !ec; }))
        return p_->refuse(from, "rename", true);
    p_->changes->retry_on_close = false;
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
    std::error_code ec;
    if (!try_save(p_->journal, [&] { stdfs::rename(p_->wpath(from), p_->wpath(to), ec); return !ec; }))
        return p_->refuse(from, "rename", true);
    p_->changes->retry_on_close = false;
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
    // syncing it, a cloud-only file being downloaded): retry briefly before failing. The failure is still "not found"
    // (0x202), the one open result the game handles (it then creates the file afresh); another result could stop the game in the SDK's
    // fs abort, which it never turns off.
    os::File* h = nullptr;
    os::OpenError why = os::OpenError::Other;
    unsigned long err = 0;
    for (int tries = 0; tries < 100; ++tries) {
        h = open_host(host, write);
        if (h) break;
        why = os::file_open_error(&err);
        if (why != os::OpenError::Busy) break;   // only a hold by another program passes
        os::sleep_for_ms(10);
    }
    if (!h) {
        const bool gone = why == os::OpenError::NotFound;
        NXLOG_W("fs", "opening %s %s failed (error %lu)%s", path.c_str(), write ? "for writing" : "for reading", err,
                gone ? "" : ": it could not be opened (another program holding it?)");
        if (journal_ && !gone) {
            if (write) p_->refuse(path, "open");
            else notice(Unreadable);
        }
        return rc::kPathNotFound;
    }
    if (write) p_->changes->resolved(path, false);
    *out = std::make_shared<HostFile>(h, mode, path, write && p_->journal ? p_->changes : nullptr, journal_);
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
    if (!os::file_times(to_u8(f.host), &out->created, &out->modified, &out->accessed)) return rc::kGenericFailure;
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
    s.changes->retry_on_close = false;
    std::error_code ec;
    if (!s.ok) return -1;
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

uint32_t Volume::commit(bool publish_slot) {
    return commit_impl(publish_slot, false);
}

uint32_t Volume::commit_impl(bool publish_slot, bool closing) {
    if (!p_->journal || read_only_) return 0;
    Impl& s = *p_;
    std::lock_guard<std::mutex> lk(s.mu);
    if (closing && !s.changes->retry_on_close) return rc::kGenericFailure;
    RootLock lock(to_u8(s.root));
    std::error_code ec;
    s.changes->retry_on_close = false;
    // A previous marker owns its work until replay succeeds. Never replace it
    // with a new marker, even if this transaction is otherwise complete.
    const bool pending = stdfs::exists(s.marker, ec);
    const bool blocked = ec || (pending && apply_marker(s.marker) < 0);
    if (blocked) notice(Unfinished);
    else s.clear_replay();
    const bool failed = s.changes->torn_write || !s.changes->failed.empty();
    s.changes->torn_write = false;
    s.changes->failed.clear();
    auto discard = [&] {
        ++s.changes->generation;
        s.tomb.clear();
        s.ok = s.fresh_work();
        if (!s.ok) NXLOG_E("fs", "Cannot prepare a clean work folder for %s", to_u8(s.root).c_str());
        return rc::kGenericFailure;
    };
    if (!s.ok || failed || blocked) return discard();
    auto not_saved = [&] {
        notice(NotSaved);
        return discard();
    };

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
            unsigned long err = 0;
            if (!flush_to_disk(it->path(), &err)) {
                ec = std::error_code(static_cast<int>(err), std::system_category());
                break;
            }
        }
    }
    // A partial listing or a failed flush cannot produce a complete, durable save.
    if (ec) {
        NXLOG_E("fs", "commit %s: the changed files could not all be listed and written to disk (%s): not committed", to_u8(s.root).c_str(),
                ec.message().c_str());
        return not_saved();
    }
    for (const std::string& d : dirs) body += "M " + d + "\n";
    for (const std::string& f : files) body += "F " + f + "\n";
    changes += static_cast<int>(dirs.size() + files.size());
    unsigned long err = 0;
    if (!try_save(true, [&] {
            std::ofstream j(s.journal_file, std::ios::binary | std::ios::trunc);
            j << body;
            j.close();
            return j && flush_to_disk(s.journal_file, &err);
        })) {
        NXLOG_E("fs", "commit %s: cannot write change list (error %lu)", to_u8(s.root).c_str(), err);
        return not_saved();
    }
    // Slot publication is tied to this exact request. Use its second chance
    // here, before the hook releases the slot, never after the player switches.
    auto decide = [&] { return os::file_replace(to_u8(s.journal_file), to_u8(s.marker)); };
    if (!try_save(true, decide) && !(publish_slot && try_save(true, decide))) {
        NXLOG_E("fs", "commit %s: cannot rename change list", to_u8(s.root).c_str());
        if (publish_slot) return not_saved();
        s.changes->retry_on_close = true;
        notice(NotSaved);
        return rc::kGenericFailure;
    }
    ++s.changes->generation;   // the marker now owns these files
    if (g_crash_point == 1) return rc::kGenericFailure;   // decided, nothing applied

    // Phase 2: apply. A crash in here is repaired by the next recover().
    const int crash = g_crash_point.load();
    int applied = apply_marker(s.marker, crash >= 2 ? crash - 1 : 0);
    if (crash >= 2) return rc::kGenericFailure;
    if (applied < 0) {
        os::sleep_for_ms(250);
        applied = apply_marker(s.marker);
        if (applied < 0) {
            notice(Unfinished);
            return discard();
        }
    }
    s.tomb.clear();
    stdfs::remove_all(s.work, ec);
    stdfs::create_directories(s.work, ec);
    next_notice[NotSaved] = next_notice[Unfinished] = 0;
    NXLOG_I("fs", "commit %s: %d changes", to_u8(s.root).c_str(), changes);
    return 0;
}

}  // namespace nxrt::services::fs
