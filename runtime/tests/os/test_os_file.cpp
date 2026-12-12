// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os files: create, positional write and read, size, resize, reopen read-only, missing file, a read error told from the end of the file.
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>

#include "nxrt/os/file.h"
#include "nxrt/os/proc.h"
#include "test_framework.h"
NXTEST_GROUP(os_file)

using namespace nxrt::os;

namespace {
std::string utf8_of(const std::filesystem::path& p) {
    auto s = p.u8string();
    return std::string(s.begin(), s.end());
}
}  // namespace

NXTEST(positional_read_write) {
    std::string path = utf8_of(std::filesystem::temp_directory_path() / ("nxrt_os_file_test_" + std::to_string(process_id()) + ".bin"));
    std::filesystem::remove(path);
    File* f = file_open_rw_create(path);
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
    CHECK_EQ(file_read_at(f, 103, buf, 8), size_t(2));   // short read at EOF
    CHECK_EQ(file_read_at(f, 500, buf, 8), size_t(0));
    char hole[1] = {1};
    CHECK_EQ(file_read_at(f, 50, hole, 1), size_t(1));
    CHECK_EQ(hole[0], char(0));
    REQUIRE(file_resize(f, 10));
    REQUIRE(file_size(f, &sz));
    CHECK_EQ(sz, uint64_t(10));
    file_close(f);

    File* r = file_open_read(path);
    REQUIRE(r != nullptr);
    CHECK_EQ(file_read_at(r, 0, buf, 5), size_t(5));
    CHECK(std::memcmp(buf, "hello", 5) == 0);
    file_close(r);
    std::filesystem::remove(path);
    CHECK(file_open_read(path) == nullptr);
}

NXTEST(utf8_path) {
    std::u8string name = u8"nxrt_os_\u00e4\u00f6_";
    for (char c : std::to_string(process_id())) name += static_cast<char8_t>(c);
    name += u8".bin";
    std::filesystem::path p = std::filesystem::temp_directory_path() / name;
    std::string path = utf8_of(p);
    File* f = file_open_rw_create(path);
    REQUIRE(f != nullptr);
    file_close(f);
    CHECK(std::filesystem::exists(p));
    std::filesystem::remove(p);
}

NXTEST(open_modes_flush_replace_times) {
    namespace fs = std::filesystem;
    const fs::path dir = fs::temp_directory_path() / ("nxrt_os_file_modes_" + std::to_string(process_id()));
    fs::remove_all(dir);
    fs::create_directories(dir);
    const std::string a = utf8_of(dir / "a.bin"), b = utf8_of(dir / "b.bin");
    CHECK(file_open_rw_existing(a) == nullptr);             // not there yet
    File* f = file_open_rw_new(a);
    REQUIRE(f != nullptr);
    CHECK(file_open_rw_new(a) == nullptr);                  // CREATE_NEW / O_EXCL: it exists now
    CHECK_EQ(file_write_at(f, 0, "abc", 3), size_t(3));
    CHECK(file_flush(f));
    file_close(f);
    f = file_open_rw_existing(a);
    REQUIRE(f != nullptr);
    char buf[4] = {};
    CHECK_EQ(file_read_at(f, 0, buf, 3), size_t(3));
    CHECK(std::memcmp(buf, "abc", 3) == 0);
    file_close(f);

    int64_t created = 0, modified = 0, accessed = 0;
    REQUIRE(file_times(a, &created, &modified, &accessed));
    CHECK(modified > 1600000000 && created > 1600000000 && accessed > 1600000000);
    CHECK(!file_times(b, &created, &modified, &accessed));

    f = file_open_rw_create(b);                             // replaced below
    REQUIRE(f != nullptr);
    file_close(f);
    CHECK(file_replace(a, b));
    CHECK(!fs::exists(dir / "a.bin"));
    f = file_open_read(b);
    REQUIRE(f != nullptr);
    CHECK_EQ(file_read_at(f, 0, buf, 3), size_t(3));
    CHECK(std::memcmp(buf, "abc", 3) == 0);
    file_close(f);
    fs::remove_all(dir);
}

NXTEST(create_truncates_and_syncs) {
    std::string path = utf8_of(std::filesystem::temp_directory_path() / ("nxrt_os_create_test_" + std::to_string(process_id()) + ".bin"));
    std::filesystem::remove(path);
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
    std::filesystem::remove(path);
}

// file_try_read_at: the end of the file is a short success, an I/O error is false (fs_volume returns kGenericFailure for it). The error:
// reading a directory (EISDIR on Linux; Windows does not open a directory as a file, so that half is skipped there).
NXTEST(try_read_tells_error_from_eof) {
    std::string path = utf8_of(std::filesystem::temp_directory_path() / ("nxrt_os_file_try_" + std::to_string(process_id()) + ".bin"));
    std::filesystem::remove(path);
    File* f = file_open_rw_create(path);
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
    file_close(f);
    std::filesystem::remove(path);

    File* d = file_open_read(utf8_of(std::filesystem::temp_directory_path()));
    if (!d) {
        nxtest::skip("a directory does not open as a file here");
        return;
    }
    got = 99;
    CHECK(!file_try_read_at(d, 0, buf, 8, &got));
    CHECK_EQ(got, size_t(0));
    file_close(d);
}
