// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os files: the open modes and why an open failed, positional reads and writes, size, resize, an I/O error told from the end of the
// file, flush, replace and times.
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>

#ifdef _WIN32
#include <windows.h>
#endif

#include "nxrt/os/file.h"
#include "nxrt/os/proc.h"
#include "test_framework.h"
NXTEST_GROUP(os_file)

using namespace nxrt::os;
namespace fs = std::filesystem;

namespace {
std::string utf8_of(const fs::path& p) {
    const auto s = p.u8string();
    return std::string(s.begin(), s.end());
}
// A folder of its own for one test, removed at the end.
struct TempDir {
    fs::path p;
    explicit TempDir(const char* tag) : p(fs::temp_directory_path() / (std::string("nxrt_os_file_") + tag + "_" + std::to_string(process_id()))) {
        std::error_code ec;
        fs::remove_all(p, ec);
        fs::create_directories(p);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(p, ec);
    }
    std::string file(const fs::path& name) const { return utf8_of(p / name); }
};
}  // namespace

NXTEST(positional_read_write) {
    TempDir t("rw");
    const std::string path = t.file("a.bin");
    File* f = file_open_rw_new(path);
    REQUIRE(f != nullptr);
    CHECK_EQ(file_write_at(f, 0, "hello", 5), size_t(5));
    CHECK_EQ(file_write_at(f, 100, "world", 5), size_t(5));
    uint64_t sz = 0;
    REQUIRE(file_size(f, &sz));
    CHECK_EQ(sz, uint64_t(105));
    char buf[8] = {};
    CHECK_EQ(file_read_at(f, 100, buf, 5), size_t(5));
    CHECK(std::memcmp(buf, "world", 5) == 0);
    CHECK_EQ(file_read_at(f, 0, buf, 5), size_t(5));
    CHECK(std::memcmp(buf, "hello", 5) == 0);
    CHECK_EQ(file_read_at(f, 103, buf, 8), size_t(2));   // short at the end of the file
    CHECK_EQ(file_read_at(f, 500, buf, 8), size_t(0));
    char hole[1] = {1};
    CHECK_EQ(file_read_at(f, 50, hole, 1), size_t(1));
    CHECK_EQ(hole[0], char(0));
    REQUIRE(file_resize(f, 10));
    REQUIRE(file_size(f, &sz));
    CHECK_EQ(sz, uint64_t(10));
    file_close(f);
    f = file_open_read(path);
    REQUIRE(f != nullptr);
    CHECK_EQ(file_read_at(f, 0, buf, 5), size_t(5));
    CHECK(std::memcmp(buf, "hello", 5) == 0);
    CHECK_EQ(file_write_at(f, 0, "x", 1), size_t(0));    // opened for reading only
    file_close(f);
    file_close(nullptr);
}

NXTEST(offsets_past_4_gib) {
    TempDir t("big");
    File* f = file_open_rw_new(t.file("a.bin"));
    REQUIRE(f != nullptr);
#ifdef _WIN32
    // sparse, so the test writes no 5 GiB; a volume without sparse files skips it
    DWORD n = 0;
    HANDLE h = CreateFileW((t.p / "a.bin").c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, 0, nullptr);
    const bool sparse = h != INVALID_HANDLE_VALUE && DeviceIoControl(h, 0x000900C4 /* FSCTL_SET_SPARSE */, nullptr, 0, nullptr, 0, &n, nullptr);
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    if (!sparse) {
        file_close(f);
        nxtest::skip("no sparse files on this volume");
        return;
    }
#endif
    const uint64_t at = 5ull << 30;
    CHECK_EQ(file_write_at(f, at, "far", 3), size_t(3));
    uint64_t sz = 0;
    REQUIRE(file_size(f, &sz));
    CHECK_EQ(sz, at + 3);
    char buf[4] = {};
    CHECK_EQ(file_read_at(f, at, buf, 3), size_t(3));
    CHECK(std::memcmp(buf, "far", 3) == 0);
    CHECK_EQ(file_read_at(f, at & 0xFFFFFFFFu, buf, 3), size_t(3));   // the low half of the offset alone is another place
    CHECK(std::memcmp(buf, "\0\0\0", 3) == 0);
    file_close(f);
}

NXTEST(utf8_path) {
    TempDir t("utf8");
    const fs::path name = fs::path(u8"\u00e4\u00f6_\u6226.bin");
    File* f = file_open_rw_new(t.file(name));
    REQUIRE(f != nullptr);
    file_close(f);
    CHECK(fs::exists(t.p / name));
}

NXTEST(open_modes_and_errors) {
    TempDir t("modes");
    const std::string a = t.file("a.bin");
    unsigned long code = 0;
    CHECK(file_open_read(a) == nullptr);
    CHECK(file_open_error(&code) == OpenError::NotFound);
    CHECK(code != 0);
    CHECK(file_open_rw_existing(a) == nullptr);
    CHECK(file_open_error() == OpenError::NotFound);
    CHECK(file_open_read(t.file(fs::path("no_folder") / "a.bin")) == nullptr);
    CHECK(file_open_error() == OpenError::NotFound);
    File* f = file_open_rw_new(a);
    REQUIRE(f != nullptr);
    CHECK(file_open_rw_new(a) == nullptr);   // it exists now
    CHECK(file_open_error() == OpenError::Other);
    CHECK_EQ(file_write_at(f, 0, "abc", 3), size_t(3));
    CHECK(file_flush(f));
    File* g = file_open_rw_existing(a);      // shared with the first handle
    REQUIRE(g != nullptr);
    char buf[4] = {};
    CHECK_EQ(file_read_at(g, 0, buf, 3), size_t(3));
    CHECK(std::memcmp(buf, "abc", 3) == 0);
    file_close(g);
    file_close(f);
#ifdef _WIN32
    HANDLE h = CreateFileW((t.p / "a.bin").c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);   // held without sharing
    REQUIRE(h != INVALID_HANDLE_VALUE);
    CHECK(file_open_read(a) == nullptr);
    CHECK(file_open_error(&code) == OpenError::Busy);
    CHECK_EQ(code, static_cast<unsigned long>(ERROR_SHARING_VIOLATION));
    CHECK(file_sync_path(a, &code) == SyncResult::NotOpened);
    CHECK_EQ(code, static_cast<unsigned long>(ERROR_SHARING_VIOLATION));
    CloseHandle(h);
#endif
}

NXTEST(sync_replace_times) {
    TempDir t("replace");
    const std::string a = t.file("a.bin"), b = t.file("b.bin");
    unsigned long code = 99;
    CHECK(file_sync_path(a, &code) == SyncResult::NotOpened);
    CHECK(code != 0 && code != 99);
    File* f = file_open_rw_new(a);
    REQUIRE(f != nullptr);
    CHECK_EQ(file_write_at(f, 0, "abc", 3), size_t(3));
    file_close(f);
    CHECK(file_sync_path(a, &code) == SyncResult::Ok);
    CHECK_EQ(code, 0ul);

    int64_t created = 0, modified = 0, accessed = 0;
    REQUIRE(file_times(a, &created, &modified, &accessed));
    CHECK(modified > 1600000000 && created > 1600000000 && accessed > 1600000000);
    CHECK(modified < 100000000000 && created < 100000000000 && accessed < 100000000000);   // seconds, not finer units
    CHECK(!file_times(b, &created, &modified, &accessed));

    f = file_open_rw_new(b);   // replaced below
    REQUIRE(f != nullptr);
    file_close(f);
    CHECK(file_replace(a, b));
    CHECK(!fs::exists(t.p / "a.bin"));
    CHECK(!file_replace(a, b));   // nothing to rename any more
    f = file_open_read(b);
    REQUIRE(f != nullptr);
    char buf[4] = {};
    CHECK_EQ(file_read_at(f, 0, buf, 3), size_t(3));
    CHECK(std::memcmp(buf, "abc", 3) == 0);
    file_close(f);
}

// file_try_read_at: the end of the file is a short success, an I/O error is false (fs_volume returns kGenericFailure for it).
NXTEST(try_read_tells_error_from_eof) {
    TempDir t("try");
    File* f = file_open_rw_new(t.file("a.bin"));
    REQUIRE(f != nullptr);
    CHECK_EQ(file_write_at(f, 0, "hello", 5), size_t(5));
    char buf[8] = {};
    size_t got = 99;
    CHECK(file_try_read_at(f, 0, buf, 5, &got));
    CHECK_EQ(got, size_t(5));
    CHECK(file_try_read_at(f, 3, buf, 8, &got));   // short at the end of the file
    CHECK_EQ(got, size_t(2));
    CHECK(file_try_read_at(f, 500, buf, 8, &got));
    CHECK_EQ(got, size_t(0));
#ifdef _WIN32
    void* closed = VirtualAlloc(nullptr, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_NOACCESS);
    REQUIRE(closed != nullptr);
    got = 99;
    CHECK(!file_try_read_at(f, 0, closed, 5, &got));   // a buffer ReadFile can't write
    CHECK_EQ(got, size_t(0));
    VirtualFree(closed, 0, MEM_RELEASE);
#else
    File* d = file_open_read(utf8_of(t.p));   // a folder opens for reading here, and reading it fails (EISDIR)
    REQUIRE(d != nullptr);
    got = 99;
    CHECK(!file_try_read_at(d, 0, buf, 8, &got));
    CHECK_EQ(got, size_t(0));
    file_close(d);
#endif
    file_close(f);
}

NXTEST(create_truncates_and_syncs) {
    std::string path = utf8_of(fs::temp_directory_path() / ("nxrt_os_create_test_" + std::to_string(process_id()) + ".bin"));
    fs::remove(path);
    File* f = file_create(path);
    REQUIRE(f != nullptr);
    CHECK_EQ(file_write_at(f, 0, "0123456789", 10), size_t(10));
    CHECK(file_sync(f));
    file_close(f);
    f = file_create(path);   // an existing file is emptied
    REQUIRE(f != nullptr);
    uint64_t sz = 1;
    REQUIRE(file_size(f, &sz));
    CHECK_EQ(sz, uint64_t(0));
    CHECK_EQ(file_write_at(f, 4, "ab", 2), size_t(2));
    CHECK(file_sync(f));
    file_close(f);
    File* r = file_open_read(path);
    REQUIRE(r != nullptr);
    REQUIRE(file_size(r, &sz));
    CHECK_EQ(sz, uint64_t(6));
    file_close(r);
    fs::remove(path);
}
