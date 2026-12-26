// SPDX-License-Identifier: GPL-3.0-or-later
// Unit tests for the experimental features (nxrt/experimental.h, src/diag/experimental.cpp) and the key removal the Experimental tab's
// "off" uses (nxrt::ini_remove, nxrt::config_remove in src/diag/ini_merge.cpp and src/diag/config.cpp).
#include "test_framework.h"

#include "nxrt/config.h"
#include "nxrt/experimental.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

NXTEST_GROUP(experimental)

using namespace nxrt;

namespace {

const ExperimentalFeature* find(const char* sec, const char* key) {
    size_t n = 0;
    const ExperimentalFeature* f = experimental_features(&n);
    for (size_t i = 0; i < n; ++i)
        if (!std::strcmp(f[i].section, sec) && !std::strcmp(f[i].key, key)) return &f[i];
    return nullptr;
}

std::string read_all(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

}  // namespace

NXTEST(ini_remove_drops_only_that_key) {
    const std::string base = "; top\r\n[nvn]\r\nsplit_submit_ms = 2 ; mine\r\nreplay_threads = 2\r\n[gfx]\r\nsplit_submit_ms = 9\r\n";
    CHECK_EQ(ini_remove(base, "nvn", "split_submit_ms"), std::string("; top\r\n[nvn]\r\nreplay_threads = 2\r\n[gfx]\r\nsplit_submit_ms = 9\r\n"));
}

NXTEST(ini_remove_every_copy_case_insensitive_and_padded_headers) {
    const std::string base = "[ NVN ]\nSplit_Submit_MS=1\nx = 1\n[nvn]\nsplit_submit_ms = 3\n";
    CHECK_EQ(ini_remove(base, "nvn", "split_submit_ms"), std::string("[ NVN ]\nx = 1\n[nvn]\n"));
}

NXTEST(ini_remove_keeps_comments_and_a_missing_final_newline) {
    const std::string base = "[nvn]\n; split_submit_ms = 2\nx = 1";
    CHECK_EQ(ini_remove(base, "nvn", "split_submit_ms"), base);   // a commented-out line is not a key
    CHECK_EQ(ini_remove("[nvn]\nx = 1\nsplit_submit_ms = 2", "nvn", "split_submit_ms"), std::string("[nvn]\nx = 1\n"));
    CHECK_EQ(ini_remove("k = 1\n[s]\nk = 2\n", "", "k"), std::string("[s]\nk = 2\n"));   // before the first header: section ""
}

NXTEST(config_remove_takes_the_key_out_of_the_file_and_the_values) {
    const std::string path = (std::filesystem::temp_directory_path() / "nxrt_experimental_remove.ini").string();
    const std::string before = config_file_path();   // put back after, so a later test never writes into the temp file
    {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out << "[nvn]\nsplit_submit_ms = 2\nreplay_threads = 2\n";
    }
    CHECK(config_load_file(path.c_str()));
    CHECK(config_get_int("nvn", "split_submit_ms", 0) == 2);
    std::string err;
    CHECK(config_remove("nvn", "split_submit_ms", &err));
    CHECK(config_get_int("nvn", "split_submit_ms", 0) == 0);   // the default again
    CHECK(!config_has("nvn", "split_submit_ms"));
    CHECK(config_get_int("nvn", "replay_threads", 0) == 2);
    CHECK_EQ(read_all(path), std::string("[nvn]\nreplay_threads = 2\n"));
    CHECK(config_remove("nvn", "split_submit_ms", &err));   // nothing left to take out: still true, the file unchanged
    CHECK_EQ(read_all(path), std::string("[nvn]\nreplay_threads = 2\n"));
    config_load_file(before.c_str());   // "" or the old file; then cleared as the other tests expect
    config_clear();
    std::error_code ec;
    std::filesystem::remove(path, ec);
}

// An ini that is there but cannot be read (another program holds it without read sharing) is left as it is: the write and the removal fail
// instead of replacing every setting in it with the one key written (outside review, Dec 2026). A file not there yet is still created.
NXTEST(config_write_and_remove_leave_an_unreadable_ini_alone) {
    // held without sharing on Windows; on Linux no permission to read (root reads it all the same)
#ifndef _WIN32
    if (geteuid() == 0) {
        nxtest::skip("root can read every file");
        return;
    }
#endif
    const std::string path = (std::filesystem::temp_directory_path() / "nxrt_config_locked.ini").string();
    const std::string before = config_file_path();
    const std::string text = "[a]\nx = 1\n[b]\ny = 2\n";
    {
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        out << text;
    }
    CHECK(config_load_file(path.c_str()));
    std::string err;
    {
        // held without read sharing, but with delete sharing: a rename over it would still go through, as it did before this fix
#ifdef _WIN32
        HANDLE h = CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        CHECK(h != INVALID_HANDLE_VALUE);
#else
        CHECK(chmod(path.c_str(), 0) == 0);
#endif
        CHECK(!config_write("fefw", "save_slot", "003", &err));
        CHECK(!err.empty());
        err.clear();
        CHECK(!config_remove("a", "x", &err));
        CHECK(!err.empty());
#ifdef _WIN32
        CloseHandle(h);
#else
        CHECK(chmod(path.c_str(), 0644) == 0);
#endif
    }
    CHECK_EQ(read_all(path), text);
    CHECK(config_write("fefw", "save_slot", "003", &err));   // readable again: merged into the settings already there
    const std::string merged = read_all(path);
    CHECK(merged.find("x = 1") != std::string::npos && merged.find("y = 2") != std::string::npos);
    CHECK(merged.find("save_slot = 003") != std::string::npos);
    std::error_code ec;
    std::filesystem::remove(path, ec);
    CHECK(config_write("fefw", "save_slot", "004", &err));   // no file yet: created with the one key
    CHECK(read_all(path).find("save_slot = 004") != std::string::npos);
    config_load_file(before.c_str());
    config_clear();
    std::filesystem::remove(path, ec);
}

NXTEST(manifest_entries_are_complete) {
    size_t n = 0;
    const ExperimentalFeature* f = experimental_features(&n);
    CHECK(n > 0);
    for (size_t i = 0; i < n; ++i) {
        CHECK(f[i].section && f[i].key && f[i].on && f[i].def && f[i].title && f[i].help && f[i].tested);
        CHECK(experimental_value_on(f[i], f[i].on));    // the value written when ticked is "on"
        CHECK(!experimental_value_on(f[i], f[i].def));  // the default is "off"
    }
}

NXTEST(value_on_compares_by_meaning) {
    const ExperimentalFeature* b = find("nvn", "narrow_update_barriers");
    const ExperimentalFeature* num = find("nvn", "split_submit_ms");
    CHECK(b && num);
    if (!b || !num) return;
    CHECK(experimental_value_on(*b, "TRUE"));
    CHECK(experimental_value_on(*b, "1"));
    CHECK(!experimental_value_on(*b, "0"));
    CHECK(!experimental_value_on(*b, "no"));
    CHECK(experimental_value_on(*num, "3"));      // set by hand to another value: still on
    CHECK(!experimental_value_on(*num, "0.0"));
    CHECK(!experimental_value_on(*num, " 0 "));
    CHECK(!experimental_value_on(*num, ""));       // config_get_double reads the default, so it is off
    CHECK(experimental_value_on(*num, "Auto"));    // a mode word other than the default: on
}

NXTEST(on_text_lists_what_the_ini_sets) {
    config_load_string("[nvn]\nsplit_submit_ms = 2\nnarrow_update_barriers = false\n");
    CHECK_EQ(experimental_on_text(), std::string("[nvn] split_submit_ms = 2"));
    config_load_string("[nvn]\nreplay_threads = 2\n");
    CHECK(experimental_on_text().empty());
    config_clear();
}

NXTEST(vendor_bits) {
    CHECK(experimental_vendor_bit(0x10de) == kExpNvidia);
    CHECK(experimental_vendor_bit(0x1002) == kExpAmd);
    CHECK(experimental_vendor_bit(0x8086) == kExpIntel);
    CHECK(experimental_vendor_bit(0x5143) == 0u);
}
