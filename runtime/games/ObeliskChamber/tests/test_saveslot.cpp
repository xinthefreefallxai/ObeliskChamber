// SPDX-License-Identifier: GPL-3.0-or-later
// Save slots (ObeliskChamber_saveslot.cpp): where a Save goes when the slot picked cannot take it. Small folders made here; no game files.
#ifdef _WIN32
#include <windows.h>
#endif

#include <filesystem>
#include <fstream>
#include <string>

#include "ObeliskChamber_game.h"
#include "test_framework.h"
#include "test_platform.h"

NXTEST_GROUP(fefw_saveslot)

namespace stdfs = std::filesystem;
using namespace nxrt::games::ObeliskChamber;

namespace {

struct TempDir {
    stdfs::path p;
    explicit TempDir(const char* tag) {
        p = stdfs::temp_directory_path() / (std::string("nxrt_slot_") + tag + "_" + std::to_string(nxtest::process_id()));
        std::error_code ec;
        stdfs::remove_all(p, ec);
        stdfs::create_directories(p, ec);
    }
    ~TempDir() {
        std::error_code ec;
        stdfs::remove_all(p, ec);
    }
};

void write_file(const stdfs::path& f, const std::string& text) {
    std::error_code ec;
    stdfs::create_directories(f.parent_path(), ec);
    std::ofstream(f, std::ios::binary | std::ios::trunc) << text;
}

std::string read_file(const stdfs::path& f) {
    std::ifstream in(f, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

}  // namespace

// The New Slot row is the lowest free folder. When the save cannot move there, that folder still looks free: the save goes to the next
// free one, and the slot in use (which the player chose to keep) is not saved over (outside review, Dec 2026).
NXTEST(save_to_new_slot_that_fails_goes_to_the_next_free_slot) {
    NXTEST_WINDOWS_ONLY("an open file can be deleted on Linux");
#ifdef _WIN32
    TempDir t("newslot");
    write_file(t.p / "000" / "Auto", "slot 000");
    stdfs::create_directories(t.p / "001");                    // free (no Auto), the New Slot row
    // 001 cannot be set aside: its .bak folder holds a file another program keeps open without sharing, so it can't be cleared
    write_file(t.p / "001.bak" / "held", "x");
    HANDLE h = CreateFileW((t.p / "001.bak" / "held").c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    CHECK(h != INVALID_HANDLE_VALUE);
    const std::u8string root = t.p.u8string();
    const std::string landed = saveslot_save_to_for_tests(std::string(root.begin(), root.end()), "000", "001");
    CloseHandle(h);
    CHECK_EQ(landed, std::string("002"));
    CHECK_EQ(read_file(t.p / "002" / "Auto"), std::string("slot 000"));   // a copy of the save, which the game's write then updates
    CHECK(!stdfs::exists(t.p / "001" / "Auto"));
#endif
}

// A slot picked that takes the save: the save goes there.
NXTEST(save_to_picked_slot) {
    TempDir t("picked");
    write_file(t.p / "000" / "Auto", "slot 000");
    write_file(t.p / "001" / "Auto", "slot 001");
    const std::u8string root = t.p.u8string();
    CHECK_EQ(saveslot_save_to_for_tests(std::string(root.begin(), root.end()), "000", "001"), std::string("001"));
    CHECK_EQ(read_file(t.p / "001" / "Auto"), std::string("slot 000"));
    CHECK_EQ(read_file(t.p / "001.bak" / "Auto"), std::string("slot 001"));   // the slot saved over keeps its old save beside it
}
