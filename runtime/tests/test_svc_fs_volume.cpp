// SPDX-License-Identifier: GPL-3.0-or-later
// Host-folder volumes (fs_volume.h): plain file operations, the journalled save semantics (copy on write, tombstones, two-phase commit,
// recovery after a crash between the phases) and path hygiene.
#define _SILENCE_CXX20_U8PATH_DEPRECATION_WARNING
#include <windows.h>

#include <cstring>
#include <filesystem>
#include <fstream>
#include <thread>

#include "../src/services/fs_volume.h"
#include "nxrt/mod_notice.h"
#include "test_framework.h"

NXTEST_GROUP(svc_fs_volume)

namespace stdfs = std::filesystem;
using namespace nxrt::services::fs;

namespace {

struct TempDir {
    stdfs::path p;
    explicit TempDir(const char* tag) {
        p = stdfs::temp_directory_path() / (std::string("nxrt_fsv_") + tag + "_" + std::to_string(GetCurrentProcessId()));
        std::error_code ec;
        stdfs::remove_all(p, ec);
        stdfs::create_directories(p, ec);
    }
    ~TempDir() {
        std::error_code ec;
        stdfs::remove_all(p, ec);
    }
    std::string root(const char* leaf) const { return (p / leaf).string(); }
};

std::string read_all(Volume& v, const std::string& path) {
    std::shared_ptr<VFile> f;
    if (v.open_file(path, kModeRead, &f)) return "<open failed>";
    int64_t sz = 0;
    f->get_size(&sz);
    std::string s(static_cast<size_t>(sz), '\0');
    uint64_t got = 0;
    f->read(0, s.data(), s.size(), &got);
    s.resize(static_cast<size_t>(got));
    return s;
}

bool put(Volume& v, const std::string& path, const std::string& data, bool create = true) {
    if (create && v.create_file(path, 0) != 0) return false;
    std::shared_ptr<VFile> f;
    if (v.open_file(path, kModeWrite | kModeAppend, &f)) return false;
    return f->write(0, data.data(), data.size()) == 0 && f->set_size(static_cast<int64_t>(data.size())) == 0;
}

bool names_are(Volume& v, const std::string& dir, std::initializer_list<const char*> want) {
    std::vector<DirItem> items;
    if (v.list_dir(dir, &items)) return false;
    if (items.size() != want.size()) return false;
    size_t i = 0;
    for (const char* w : want)
        if (items[i++].name != w) return false;
    return true;
}

}  // namespace

NXTEST(normalize_paths) {
    std::string out;
    uint32_t err = 0;
    CHECK(normalize_path("/a/b", 0x301, &out, &err));
    CHECK_EQ(out, std::string("/a/b"));
    CHECK(normalize_path("//a///b//", 0x301, &out, &err));
    CHECK_EQ(out, std::string("/a/b"));
    CHECK(normalize_path("/", 0x301, &out, &err));
    CHECK_EQ(out, std::string("/"));
    CHECK(!normalize_path("a/b", 0x301, &out, &err));            // not rooted
    CHECK(!normalize_path("/a/../b", 0x301, &out, &err));
    CHECK(!normalize_path("/a/./b", 0x301, &out, &err));
    CHECK(!normalize_path("/a\\b", 0x301, &out, &err));
    CHECK(!normalize_path("/a:b", 0x301, &out, &err));
    CHECK_EQ(err, nxrt::services::fs::rc::kInvalidArgument);
    std::string longp = "/" + std::string(0x310, 'x');
    CHECK(!normalize_path(longp.c_str(), 0x301, &out, &err));
    CHECK_EQ(err, nxrt::services::fs::rc::kTooLongPath);
    char unterminated[4] = {'/', 'a', 'b', 'c'};
    CHECK(!normalize_path(unterminated, 4, &out, &err));
}

NXTEST(direct_volume_basic_operations) {
    TempDir t("direct");
    Volume v(t.root("d"), false, false, 0);
    REQUIRE(v.ok());
    CHECK_EQ(v.create_dir("/sub"), 0u);
    CHECK_EQ(v.create_dir("/sub"), rc::kPathAlreadyExists);
    CHECK_EQ(v.create_dir("/x/y"), rc::kPathNotFound);          // parent missing
    CHECK(put(v, "/sub/a.txt", "hello"));
    CHECK_EQ(v.create_file("/sub/a.txt", 0), rc::kPathAlreadyExists);
    CHECK_EQ(read_all(v, "/sub/a.txt"), std::string("hello"));
    uint32_t type = 9;
    CHECK_EQ(v.entry_type("/sub", &type), 0u);
    CHECK_EQ(type, 0u);
    CHECK_EQ(v.entry_type("/sub/a.txt", &type), 0u);
    CHECK_EQ(type, 1u);
    CHECK_EQ(v.entry_type("/nope", &type), rc::kPathNotFound);
    CHECK_EQ(v.delete_dir("/sub"), rc::kDirectoryNotEmpty);
    CHECK_EQ(v.rename_file("/sub/a.txt", "/sub/b.txt"), 0u);
    CHECK(names_are(v, "/sub", {"b.txt"}));
    CHECK_EQ(v.rename_dir("/sub", "/moved"), 0u);
    CHECK_EQ(read_all(v, "/moved/b.txt"), std::string("hello"));
    CHECK_EQ(v.delete_file("/moved/b.txt"), 0u);
    CHECK_EQ(v.delete_dir("/moved"), 0u);
    CHECK(names_are(v, "/", {}));
    // size, sparse growth
    CHECK_EQ(v.create_file("/big", 4096), 0u);
    std::shared_ptr<VFile> f;
    REQUIRE(v.open_file("/big", kModeRead, &f) == 0);
    int64_t sz = 0;
    f->get_size(&sz);
    CHECK_EQ(sz, 4096);
    // commit on a direct volume is a no-op
    CHECK_EQ(v.commit(), 0u);
}

NXTEST(file_open_modes) {
    TempDir t("modes");
    Volume v(t.root("d"), false, false, 0);
    REQUIRE(put(v, "/f", "abcd"));
    std::shared_ptr<VFile> f;
    REQUIRE(v.open_file("/f", kModeRead, &f) == 0);
    CHECK_EQ(f->write(0, "x", 1), rc::kWriteNotPermitted);
    uint64_t got = 99;
    char buf[8] = {};
    CHECK_EQ(f->read(2, buf, 8, &got), 0u);                   // short read at the end
    CHECK_EQ(got, 2u);
    CHECK_EQ(f->read(10, buf, 8, &got), 0u);                  // past the end: nothing, not an error
    CHECK_EQ(got, 0u);
    REQUIRE(v.open_file("/f", kModeWrite, &f) == 0);
    CHECK_EQ(f->write(2, "xyz", 3), rc::kNoAppend);           // would extend the file without the append mode
    CHECK_EQ(f->write(1, "XY", 2), 0u);
    CHECK_EQ(read_all(v, "/f"), std::string("aXYd"));
    REQUIRE(v.open_file("/f", kModeWrite | kModeAppend, &f) == 0);
    CHECK_EQ(f->write(4, "!!", 2), 0u);
    CHECK_EQ(read_all(v, "/f"), std::string("aXYd!!"));
    CHECK_EQ(v.open_file("/missing", kModeRead, &f), rc::kPathNotFound);
}

NXTEST(read_only_volume_refuses_writes) {
    TempDir t("ro");
    {
        Volume w(t.root("d"), false, false, 0);
        REQUIRE(put(w, "/f", "data"));
    }
    Volume v(t.root("d"), false, true, 0);
    REQUIRE(v.ok());
    CHECK_EQ(read_all(v, "/f"), std::string("data"));
    CHECK_EQ(v.create_file("/g", 0), rc::kReadOnlyFileSystem);
    CHECK_EQ(v.delete_file("/f"), rc::kReadOnlyFileSystem);
    CHECK_EQ(v.create_dir("/d"), rc::kReadOnlyFileSystem);
    std::shared_ptr<VFile> f;
    CHECK_EQ(v.open_file("/f", kModeWrite, &f), rc::kReadOnlyFileSystem);
}

NXTEST(journal_uncommitted_changes_are_dropped) {
    TempDir t("drop");
    {
        Volume v(t.root("save"), true, false, 0);
        REQUIRE(v.ok());
        CHECK(put(v, "/kept", "one"));
        CHECK_EQ(v.commit(), 0u);
        CHECK(put(v, "/lost", "two"));
        CHECK_EQ(read_all(v, "/lost"), std::string("two"));    // visible inside the session
        CHECK(put(v, "/kept", "changed", false));
        CHECK_EQ(read_all(v, "/kept"), std::string("changed"));
    }
    Volume v(t.root("save"), true, false, 0);
    CHECK_EQ(read_all(v, "/kept"), std::string("one"));         // the committed content
    uint32_t type;
    CHECK_EQ(v.entry_type("/lost", &type), rc::kPathNotFound);
    // The committed folder was never written outside commit: the file there still holds the old bytes.
    std::ifstream in(t.p / "save" / "kept", std::ios::binary);
    std::string s((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    CHECK_EQ(s, std::string("one"));
}

NXTEST(journal_commit_applies_changes_and_deletions) {
    TempDir t("commit");
    Volume v(t.root("save"), true, false, 0);
    REQUIRE(v.ok());
    CHECK_EQ(v.create_dir("/d"), 0u);
    CHECK(put(v, "/d/a", "A"));
    CHECK(put(v, "/d/b", "B"));
    CHECK(put(v, "/top", "T"));
    CHECK_EQ(v.commit(), 0u);
    CHECK(stdfs::exists(t.p / "save" / "d" / "a"));
    // modify, delete, create, rename, all in one commit
    CHECK(put(v, "/d/a", "A2", false));
    CHECK_EQ(v.delete_file("/d/b"), 0u);
    CHECK(put(v, "/d/c", "C"));
    CHECK_EQ(v.rename_file("/top", "/d/top2"), 0u);
    CHECK(names_are(v, "/d", {"a", "c", "top2"}));              // the union view before the commit
    CHECK(names_are(v, "/", {"d"}));
    CHECK(stdfs::exists(t.p / "save" / "d" / "b"));             // still committed on disk
    CHECK_EQ(v.commit(), 0u);
    CHECK(!stdfs::exists(t.p / "save" / "d" / "b"));
    CHECK(!stdfs::exists(t.p / "save" / "top"));
    CHECK(stdfs::exists(t.p / "save" / "d" / "top2"));
    CHECK_EQ(read_all(v, "/d/a"), std::string("A2"));
    CHECK(names_are(v, "/d", {"a", "c", "top2"}));
    CHECK(!stdfs::exists(t.p / "save.commit"));                 // marker removed
    // delete a directory tree that is committed, re-create it empty, commit: children are gone
    CHECK_EQ(v.delete_dir_recursive("/d"), 0u);
    CHECK_EQ(v.create_dir("/d"), 0u);
    CHECK(names_are(v, "/d", {}));
    CHECK(put(v, "/d/new", "N"));
    CHECK_EQ(v.commit(), 0u);
    CHECK(!stdfs::exists(t.p / "save" / "d" / "a"));
    CHECK_EQ(read_all(v, "/d/new"), std::string("N"));
    CHECK(names_are(v, "/d", {"new"}));
}

NXTEST(journal_delete_then_recreate_same_path) {
    TempDir t("recreate");
    Volume v(t.root("save"), true, false, 0);
    CHECK(put(v, "/f", "old"));
    CHECK_EQ(v.commit(), 0u);
    CHECK_EQ(v.delete_file("/f"), 0u);
    uint32_t type;
    CHECK_EQ(v.entry_type("/f", &type), rc::kPathNotFound);
    CHECK(put(v, "/f", "new"));
    CHECK_EQ(read_all(v, "/f"), std::string("new"));
    CHECK_EQ(v.commit(), 0u);
    CHECK_EQ(read_all(v, "/f"), std::string("new"));
    std::ifstream in(t.p / "save" / "f", std::ios::binary);
    std::string s((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    CHECK_EQ(s, std::string("new"));
}

NXTEST(journal_rename_directory_with_committed_children) {
    TempDir t("rendir");
    Volume v(t.root("save"), true, false, 0);
    CHECK_EQ(v.create_dir("/a"), 0u);
    CHECK_EQ(v.create_dir("/a/sub"), 0u);
    CHECK(put(v, "/a/x", "X"));
    CHECK(put(v, "/a/sub/y", "Y"));
    CHECK_EQ(v.commit(), 0u);
    CHECK_EQ(v.rename_dir("/a", "/b"), 0u);
    CHECK(names_are(v, "/", {"b"}));
    CHECK_EQ(read_all(v, "/b/sub/y"), std::string("Y"));
    CHECK_EQ(v.commit(), 0u);
    CHECK(!stdfs::exists(t.p / "save" / "a"));
    CHECK_EQ(read_all(v, "/b/x"), std::string("X"));
    CHECK_EQ(read_all(v, "/b/sub/y"), std::string("Y"));
}

NXTEST(journal_crash_after_decision_rolls_forward) {
    TempDir t("crash1");
    {
        Volume v(t.root("save"), true, false, 0);
        CHECK(put(v, "/f", "before"));
        CHECK_EQ(v.commit(), 0u);
        CHECK(put(v, "/f", "after", false));
        CHECK(put(v, "/g", "G"));
        Volume::set_crash_point_for_tests(1);       // decided (marker renamed), nothing applied
        CHECK(v.commit() != 0);
        Volume::set_crash_point_for_tests(0);
        CHECK(stdfs::exists(t.p / "save.commit"));
        // the committed folder is still the old state
        std::ifstream in(t.p / "save" / "f", std::ios::binary);
        std::string s((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        CHECK_EQ(s, std::string("before"));
    }   // the "crashed" process goes away: work folder kept because the marker exists
    Volume v(t.root("save"), true, false, 0);       // next mount recovers
    CHECK_EQ(read_all(v, "/f"), std::string("after"));
    CHECK_EQ(read_all(v, "/g"), std::string("G"));
    CHECK(!stdfs::exists(t.p / "save.commit"));
}

NXTEST(journal_crash_inside_apply_rolls_forward) {
    TempDir t("crash2");
    {
        Volume v(t.root("save"), true, false, 0);
        CHECK(put(v, "/a", "1"));
        CHECK(put(v, "/b", "2"));
        CHECK(put(v, "/c", "3"));
        Volume::set_crash_point_for_tests(2);       // stop after the first applied step
        CHECK(v.commit() != 0);
        Volume::set_crash_point_for_tests(0);
    }
    Volume v(t.root("save"), true, false, 0);
    CHECK_EQ(read_all(v, "/a"), std::string("1"));
    CHECK_EQ(read_all(v, "/b"), std::string("2"));
    CHECK_EQ(read_all(v, "/c"), std::string("3"));
}

// A path deleted and written again before the commit has a D and an F line; a commit stopped after its F was applied must not lose the
// new file when it is run again at the next start (the D ran a second time over the file already moved in).
NXTEST(journal_crash_after_recreate_moved_keeps_new_file) {
    TempDir t("crash_recreate");
    {
        Volume v(t.root("save"), true, false, 0);
        CHECK(put(v, "/f", "old"));
        CHECK_EQ(v.commit(), 0u);
        CHECK(put(v, "/tmp", "new"));
        CHECK_EQ(v.delete_file("/f"), 0u);
        CHECK_EQ(v.rename_file("/tmp", "/f"), 0u);     // a rename onto a deleted path keeps its tombstone: D f and F f
        Volume::set_crash_point_for_tests(3);       // stop after two steps: D f, F f
        CHECK(v.commit() != 0);
        Volume::set_crash_point_for_tests(0);
        CHECK(stdfs::exists(t.p / "save.commit"));  // stopped before the end
    }
    Volume v(t.root("save"), true, false, 0);
    CHECK_EQ(read_all(v, "/f"), std::string("new"));
    CHECK(!stdfs::exists(t.p / "save.commit"));
}

// The same for a folder deleted whole and made again with new files: the replay keeps what was moved and still removes the rest.
NXTEST(journal_crash_after_folder_recreate_keeps_new_files) {
    TempDir t("crash_redir");
    {
        Volume v(t.root("save"), true, false, 0);
        CHECK_EQ(v.create_dir("/d"), 0u);
        CHECK(put(v, "/d/a", "A1"));
        CHECK(put(v, "/d/b", "B1"));
        CHECK_EQ(v.commit(), 0u);
        CHECK_EQ(v.delete_dir_recursive("/d"), 0u);
        CHECK_EQ(v.create_dir("/d"), 0u);
        CHECK(put(v, "/d/a", "A2"));
        Volume::set_crash_point_for_tests(4);       // stop after three steps: D d, M d, F d/a
        CHECK(v.commit() != 0);
        Volume::set_crash_point_for_tests(0);
    }
    Volume v(t.root("save"), true, false, 0);
    CHECK_EQ(read_all(v, "/d/a"), std::string("A2"));
    uint32_t type;
    CHECK_EQ(v.entry_type("/d/b", &type), rc::kPathNotFound);
}

// A delete the commit could not do (the file held open by another program) is not counted as done: the marker stays and the next
// commit finishes it, instead of the deleted file coming back (outside review, Dec 2026).
NXTEST(journal_failed_delete_keeps_the_commit) {
    TempDir t("faildel");
    Volume v(t.root("save"), true, false, 0);
    CHECK(put(v, "/f", "F"));
    CHECK(put(v, "/g", "G"));
    CHECK_EQ(v.commit(), 0u);
    CHECK_EQ(v.delete_file("/f"), 0u);
    CHECK(put(v, "/g", "G2", false));
    HANDLE h = CreateFileW((t.p / "save" / "f").c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    CHECK(h != INVALID_HANDLE_VALUE);
    CHECK(v.commit() != 0);
    CHECK(stdfs::exists(t.p / "save.commit"));                   // decided, not finished
    uint32_t type;
    CHECK_EQ(v.entry_type("/f", &type), rc::kPathNotFound);     // still deleted as the game sees it
    CloseHandle(h);
    CHECK_EQ(v.commit(), 0u);
    CHECK(!stdfs::exists(t.p / "save" / "f"));
    CHECK(!stdfs::exists(t.p / "save.commit"));
    CHECK_EQ(read_all(v, "/g"), std::string("G2"));
}

// A file the marker moves that is neither in the work folder nor in the committed one is lost: the marker is not removed as finished.
// The marker's other steps still run (a later commit may replace the marker, and what it had left undone would be lost).
NXTEST(journal_replay_with_a_missing_file_keeps_the_marker) {
    TempDir t("missingf");
    stdfs::create_directories(t.p / "save");
    stdfs::create_directories(t.p / "save.work.4000000000");   // a process that no longer runs
    std::ofstream(t.p / "save.work.4000000000" / "here", std::ios::binary) << "H";
    std::ofstream(t.p / "save.commit", std::ios::binary) << "W " << (t.p / "save.work.4000000000").string() << "\nR " << (t.p / "save").string()
                                                         << "\nF gone\nF here\n";
    {
        Volume v(t.root("save"), true, false, 0);
        CHECK(stdfs::exists(t.p / "save.commit"));
        CHECK(stdfs::exists(t.p / "save.work.4000000000"));     // kept with its marker
        CHECK_EQ(read_all(v, "/here"), std::string("H"));       // the step after the missing file was done
    }
}

// The save folder moved after a commit was decided (the per-update layout change renames save to save-131072 with the marker and work
// folder in it): the commit is finished where the folder is now, never in the folder at its old path (by then another update's).
NXTEST(journal_replay_after_the_save_folder_moved) {
    TempDir t("moved");
    const stdfs::path before = t.p / "base", after = t.p / "base-131072";
    {
        Volume v((before / "save").string(), true, false, 0);
        CHECK(put(v, "/f", "old"));
        CHECK_EQ(v.commit(), 0u);
        CHECK(put(v, "/f", "new", false));
        CHECK(put(v, "/g", "G"));
        Volume::set_crash_point_for_tests(1);       // decided (marker renamed), nothing applied
        CHECK(v.commit() != 0);
        Volume::set_crash_point_for_tests(0);
    }
    stdfs::rename(before, after);
    stdfs::create_directories(before / "save");    // the newest update's folder at the old path
    {
        Volume v((after / "save").string(), true, false, 0);
        CHECK_EQ(read_all(v, "/f"), std::string("new"));
        CHECK_EQ(read_all(v, "/g"), std::string("G"));
        CHECK(!stdfs::exists(after / "save.commit"));
    }
    CHECK(!stdfs::exists(before / "save" / "f"));
    CHECK(!stdfs::exists(before / "save" / "g"));
}

// A read-only mount of a save that is also mounted writable reads the committed state and leaves the writable mount's
// uncommitted writes alone (they shared the work folder's name, and the read-only mount removed it).
NXTEST(journal_read_only_mount_keeps_pending_writes) {
    TempDir t("romount");
    Volume w(t.root("save"), true, false, 0);
    CHECK(put(w, "/f", "base"));
    CHECK_EQ(w.commit(), 0u);
    CHECK(put(w, "/f", "pending", false));
    {
        Volume r(t.root("save"), true, true, 0);
        CHECK(r.ok());
        CHECK_EQ(read_all(r, "/f"), std::string("base"));
    }
    CHECK_EQ(read_all(w, "/f"), std::string("pending"));
    CHECK_EQ(w.commit(), 0u);
    std::ifstream in(t.p / "save" / "f", std::ios::binary);
    std::string s((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    CHECK_EQ(s, std::string("pending"));
}

NXTEST(journal_crash_before_decision_changes_nothing) {
    TempDir t("crash0");
    {
        Volume v(t.root("save"), true, false, 0);
        CHECK(put(v, "/f", "base"));
        CHECK_EQ(v.commit(), 0u);
        CHECK(put(v, "/f", "wip", false));
        // process killed with only a half written journal and no marker
        std::ofstream(t.p / ("save.journal." + std::to_string(GetCurrentProcessId()))) << "W x\nR y\nD f\n";
    }
    stdfs::remove(t.p / ("save.journal." + std::to_string(GetCurrentProcessId())));
    Volume v(t.root("save"), true, false, 0);
    CHECK_EQ(read_all(v, "/f"), std::string("base"));
}

NXTEST(journal_dead_process_leftovers_are_discarded) {
    TempDir t("dead");
    stdfs::create_directories(t.p / "save");
    stdfs::create_directories(t.p / "save.work.4000000000");   // a pid that does not run
    std::ofstream(t.p / "save.journal.4000000000") << "junk";
    Volume v(t.root("save"), true, false, 0);
    CHECK(!stdfs::exists(t.p / "save.work.4000000000"));
    CHECK(!stdfs::exists(t.p / "save.journal.4000000000"));
}

NXTEST(journal_space_accounting) {
    TempDir t("space");
    Volume v(t.root("save"), true, false, 1000);
    CHECK_EQ(v.capacity(), 1000u);
    CHECK(put(v, "/f", std::string(300, 'x')));
    CHECK_EQ(v.used_bytes(), 300u);
    CHECK_EQ(v.commit(), 0u);
    CHECK_EQ(v.used_bytes(), 300u);
    CHECK_EQ(v.delete_file("/f"), 0u);
    CHECK_EQ(v.used_bytes(), 0u);
}

// move_pending (save slots, #292): the save moves to another folder while the game writes it. The uncommitted writes and deletions of
// the folder left go to the new one; the folder left keeps its committed state; a file still open keeps writing into its new place.
NXTEST(journal_move_pending) {
    TempDir t("movepending");
    {
        Volume v(t.root("save"), true, false, 0);
        CHECK(v.create_dir("/001") == 0);
        CHECK(put(v, "/001/Global", "old global"));
        CHECK(put(v, "/001/Auto", "old auto"));
        CHECK(put(v, "/001/Route_A", "route a"));
        CHECK(put(v, "/001/Gone", "gone"));
        CHECK(v.commit() == 0);
    }
    Volume v(t.root("save"), true, false, 0);
    std::shared_ptr<VFile> held;
    CHECK(v.open_file("/001/Global", kModeWrite | kModeAppend, &held) == 0);   // the game writes Global and keeps it open
    CHECK(held->write(0, "new", 3) == 0);
    CHECK(v.delete_file("/001/Gone") == 0);
    // the slot module copies the committed folder, then hands the pending changes over
    stdfs::copy(t.p / "save" / "001", t.p / "save" / "002", stdfs::copy_options::recursive);
    CHECK(put(v, "/002/Stale", "dropped"));                                      // pending under the target: dropped
    CHECK_EQ(v.move_pending("/001", "/002"), 2);                                  // Global and the deletion of Gone
    CHECK(held->write(3, " GLOBAL", 7) == 0);                                    // the open handle writes into the new place
    held->set_size(10);
    held.reset();
    CHECK(put(v, "/002/Auto", "new auto", false));
    CHECK_EQ(read_all(v, "/001/Global"), std::string("old global"));            // the slot left reads its committed state
    CHECK(names_are(v, "/001", {"Auto", "Global", "Gone", "Route_A"}));
    CHECK(names_are(v, "/002", {"Auto", "Global", "Route_A"}));
    CHECK(v.commit() == 0);
    CHECK_EQ(read_all(v, "/002/Global"), std::string("new GLOBAL"));
    CHECK_EQ(read_all(v, "/002/Auto"), std::string("new auto"));
    CHECK_EQ(read_all(v, "/002/Route_A"), std::string("route a"));
    CHECK_EQ(read_all(v, "/001/Global"), std::string("old global"));
    CHECK_EQ(read_all(v, "/001/Auto"), std::string("old auto"));
    CHECK(stdfs::exists(t.p / "save" / "001" / "Gone"));
    CHECK(!stdfs::exists(t.p / "save" / "002" / "Gone"));
    CHECK_EQ(v.move_pending("/001", "/001/x"), -1);                               // into itself
}

// ---- saves that Windows refuses (code review of Dec 22 2026: SYS-01, SYS-02, SYS-03) -------------------------------------------------------

namespace {

// Another program's hold on a host file: `share` is what it lets others do meanwhile.
struct Hold {
    HANDLE h;
    Hold(const stdfs::path& p, DWORD share) : h(CreateFileW(p.c_str(), GENERIC_READ | GENERIC_WRITE, share, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr)) {}
    ~Hold() { release(); }
    void release() {
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        h = INVALID_HANDLE_VALUE;
    }
    bool ok() const { return h != INVALID_HANDLE_VALUE; }
};
constexpr DWORD kShareNoDelete = FILE_SHARE_READ | FILE_SHARE_WRITE;   // can be read and written, not renamed or deleted

std::string on_disk(const stdfs::path& p) {
    std::ifstream in(p, std::ios::binary);
    if (!in) return "<missing>";
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}
stdfs::path beside(const TempDir& t, const char* what) { return t.p / (std::string("save.") + what + "." + std::to_string(GetCurrentProcessId())); }
size_t notices() { return nxrt::modnotice::entries_for_tests().size(); }

// The save as the game writes it: Global, then the slot's file, then one commit.
void first_save(Volume& v) {
    CHECK(put(v, "/Global", "old global"));
    CHECK(put(v, "/Auto", std::string(64, 'a')));
    CHECK_EQ(v.commit(), 0u);
    nxrt::modnotice::reset_for_tests();
}

}  // namespace

// One file of a save fails half way and the next one works, so the game commits: nothing of that save is committed, the player is told
// once, and the save after it works, though the half written file could not be deleted yet.
NXTEST(refused_write_is_not_committed) {
    TempDir t("badwrite");
    {
        Volume v(t.root("save"), true, false, 0);
        first_save(v);
        std::shared_ptr<VFile> f;
        CHECK_EQ(v.open_file("/Auto", kModeWrite | kModeAppend, &f), 0u);
        Hold hold(beside(t, "work") / "Auto", kShareNoDelete);
        REQUIRE(hold.ok());
        const std::string b(32, 'b');
        CHECK_EQ(f->write(0, b.data(), b.size()), 0u);
        // stands in for a full disk: Windows can't read this buffer, so the second half can't be written
        void* none = VirtualAlloc(nullptr, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_NOACCESS);
        CHECK(f->write(32, none, b.size()) != 0);
        VirtualFree(none, 0, MEM_RELEASE);
        f.reset();
        CHECK(put(v, "/Global", "new global", false));
        CHECK(v.commit() != 0);
        CHECK_EQ(notices(), size_t{1});
        CHECK_EQ(read_all(v, "/Auto"), std::string(64, 'a'));
        CHECK_EQ(read_all(v, "/Global"), std::string("old global"));
        CHECK(put(v, "/Global", "third", false));                   // the next save
        CHECK_EQ(v.commit(), 0u);
        CHECK_EQ(on_disk(t.p / "save" / "Global"), std::string("third"));
        CHECK_EQ(on_disk(t.p / "save" / "Auto"), std::string(64, 'a'));
    }
    Volume v(t.root("save"), true, false, 0);
    CHECK_EQ(read_all(v, "/Auto"), std::string(64, 'a'));
    nxrt::modnotice::reset_for_tests();
}

// A hold that ends within the second costs nothing.
NXTEST(write_waits_for_a_short_hold) {
    TempDir t("shortwrite");
    Volume v(t.root("save"), true, false, 0);
    first_save(v);
    std::shared_ptr<VFile> f;
    CHECK_EQ(v.open_file("/Auto", kModeWrite | kModeAppend, &f), 0u);
    Hold hold(beside(t, "work") / "Auto", FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE);
    REQUIRE(hold.ok());
    CHECK(LockFile(hold.h, 0, 0, 32, 0));
    std::thread other([&] {
        Sleep(200);
        hold.release();
    });
    const std::string b(64, 'b');
    CHECK_EQ(f->write(0, b.data(), b.size()), 0u);
    other.join();
    f.reset();
    CHECK_EQ(v.commit(), 0u);
    CHECK_EQ(on_disk(t.p / "save" / "Auto"), b);
    CHECK_EQ(notices(), size_t{0});
}

// A file deleted and not made again: the committed one stays.
NXTEST(refused_create_is_not_committed) {
    TempDir t("badcreate");
    Volume v(t.root("save"), true, false, 0);
    first_save(v);
    CHECK_EQ(v.delete_file("/Auto"), 0u);
    CHECK(v.create_file("/Auto", int64_t{1} << 62) != 0);            // no disk has room for it
    CHECK(put(v, "/Global", "new global", false));
    CHECK(v.commit() != 0);
    CHECK_EQ(on_disk(t.p / "save" / "Auto"), std::string(64, 'a'));
    CHECK_EQ(on_disk(t.p / "save" / "Global"), std::string("old global"));
    CHECK_EQ(notices(), size_t{1});
    // the same, but made again after all: a whole save
    CHECK_EQ(v.delete_file("/Auto"), 0u);
    CHECK(v.create_file("/Auto", int64_t{1} << 62) != 0);
    CHECK(put(v, "/Auto", "whole"));
    CHECK_EQ(v.commit(), 0u);
    CHECK_EQ(on_disk(t.p / "save" / "Auto"), std::string("whole"));
    nxrt::modnotice::reset_for_tests();
}

// "Not found" and "already exists" are answers the game asks for in every save, not failures.
NXTEST(ordinary_answers_do_not_refuse_the_save) {
    TempDir t("answers");
    Volume v(t.root("save"), true, false, 0);
    first_save(v);
    std::shared_ptr<VFile> f;
    CHECK_EQ(v.open_file("/Route_A", kModeWrite, &f), rc::kPathNotFound);
    CHECK_EQ(v.create_file("/Auto", 0), rc::kPathAlreadyExists);
    CHECK_EQ(v.delete_file("/none"), rc::kPathNotFound);
    CHECK_EQ(v.create_dir("/no/dir"), rc::kPathNotFound);
    CHECK(put(v, "/Route_A", "R"));
    CHECK_EQ(v.commit(), 0u);
    CHECK_EQ(on_disk(t.p / "save" / "Route_A"), std::string("R"));
    CHECK_EQ(notices(), size_t{0});
}

// A file that could not be opened for writing, and could a moment later, is whole.
NXTEST(refused_open_then_written_is_committed) {
    TempDir t("openagain");
    Volume v(t.root("save"), true, false, 0);
    first_save(v);
    Hold hold(t.p / "save" / "Auto", 0);
    REQUIRE(hold.ok());
    std::shared_ptr<VFile> f;
    CHECK(v.open_file("/Auto", kModeWrite | kModeAppend, &f) != 0);
    CHECK(!stdfs::exists(beside(t, "work") / "Auto"));               // no part of a copy left
    hold.release();
    CHECK(put(v, "/Auto", "new", false));
    CHECK_EQ(v.commit(), 0u);
    CHECK_EQ(on_disk(t.p / "save" / "Auto"), std::string("new"));
    nxrt::modnotice::reset_for_tests();
}

// The change list is held by another program when it is renamed to the marker: a short hold is waited for.
NXTEST(commit_waits_for_a_held_change_list) {
    TempDir t("heldlist");
    Volume v(t.root("save"), true, false, 0);
    first_save(v);
    CHECK(put(v, "/Auto", "new", false));
    Hold hold(beside(t, "journal"), kShareNoDelete);
    REQUIRE(hold.ok());
    std::thread other([&] {
        Sleep(300);
        hold.release();
    });
    CHECK_EQ(v.commit(), 0u);
    other.join();
    CHECK_EQ(on_disk(t.p / "save" / "Auto"), std::string("new"));
    CHECK_EQ(notices(), size_t{0});
}

// Held for longer: the commit fails and is said on screen; the unmount commits the save. Not when something was written after the
// failed commit: the game did not commit that.
NXTEST(failed_commit_is_tried_again_at_unmount) {
    TempDir t("redo");
    {
        Volume v(t.root("save"), true, false, 0);
        first_save(v);
        CHECK(put(v, "/Auto", "new", false));
        Hold hold(beside(t, "journal"), kShareNoDelete);
        REQUIRE(hold.ok());
        CHECK(v.commit() != 0);
        CHECK_EQ(notices(), size_t{1});
        CHECK_EQ(on_disk(t.p / "save" / "Auto"), std::string(64, 'a'));
    }
    CHECK_EQ(on_disk(t.p / "save" / "Auto"), std::string("new"));
    CHECK_EQ(notices(), size_t{2});                                  // "saved after all"
    {
        Volume v(t.root("save"), true, false, 0);
        CHECK(put(v, "/Auto", "newer", false));
        Hold hold(beside(t, "journal"), kShareNoDelete);
        REQUIRE(hold.ok());
        CHECK(v.commit() != 0);
        CHECK(put(v, "/Global", "not committed", false));
    }
    CHECK_EQ(on_disk(t.p / "save" / "Auto"), std::string("new"));
    CHECK_EQ(on_disk(t.p / "save" / "Global"), std::string("old global"));
    nxrt::modnotice::reset_for_tests();
}

// A save opened again while the mount before it still tries its commit: the new mount waits and sees that save.
NXTEST(new_mount_waits_for_the_commit_at_unmount) {
    TempDir t("redomount");
    auto v = std::make_unique<Volume>(t.root("save"), true, false, 0);
    first_save(*v);
    CHECK(put(*v, "/Auto", "new", false));
    Hold hold(beside(t, "journal"), kShareNoDelete);
    REQUIRE(hold.ok());
    CHECK(v->commit() != 0);
    std::thread closing([&] { v.reset(); });
    std::thread other([&] {
        Sleep(400);
        hold.release();
    });
    Sleep(100);
    {
        Volume w(t.root("save"), true, false, 0);
        CHECK(w.ok());
        CHECK_EQ(read_all(w, "/Auto"), std::string("new"));
        CHECK(put(w, "/Auto", "newer", false));
        CHECK_EQ(w.commit(), 0u);
    }
    closing.join();
    other.join();
    CHECK_EQ(on_disk(t.p / "save" / "Auto"), std::string("newer"));
    nxrt::modnotice::reset_for_tests();
}

// A save file that is there but can't be opened (held for longer than the 2 s it is tried). The game is told "not found", the one answer
// it handles, and then creates the file (save review of Dec 6 2026): that is refused, so the old file is not emptied. Only a whole save
// written once the hold is over replaces it. The player is told not to save before that.
NXTEST(unreadable_save_is_not_replaced_by_an_empty_one) {
    TempDir t("unread");
    Volume v(t.root("save"), true, false, 0);
    first_save(v);
    Hold hold(t.p / "save" / "Auto", 0);
    REQUIRE(hold.ok());
    std::shared_ptr<VFile> f;
    CHECK_EQ(v.open_file("/Auto", kModeRead, &f), rc::kPathNotFound);
    CHECK_EQ(notices(), size_t{1});
    CHECK_EQ(v.create_file("/Auto", 0), rc::kPathAlreadyExists);
    CHECK_EQ(v.commit(), 0u);                                        // nothing to commit
    hold.release();
    CHECK_EQ(on_disk(t.p / "save" / "Auto"), std::string(64, 'a'));
    CHECK_EQ(read_all(v, "/Auto"), std::string(64, 'a'));
    CHECK(put(v, "/Auto", "a new game", false));
    CHECK_EQ(v.commit(), 0u);
    CHECK_EQ(on_disk(t.p / "save" / "Auto"), std::string("a new game"));
    nxrt::modnotice::reset_for_tests();
}

// A decided commit that can't be finished keeps its work folder over a new mount in the same process, whatever separators the save's
// path has (the game's save paths have both).
NXTEST(unfinished_commit_survives_a_new_mount) {
    TempDir t("keptwork");
    const std::string root = t.p.string() + "/save";
    Hold* hold = nullptr;
    {
        Volume v(root, true, false, 0);
        first_save(v);
        CHECK(put(v, "/Auto", "new", false));
        CHECK(put(v, "/Global", "new global", false));
        hold = new Hold(t.p / "save" / "Auto", kShareNoDelete);
        CHECK(v.commit() != 0);
        CHECK_EQ(notices(), size_t{1});
    }
    Volume v(root, true, false, 0);
    CHECK_EQ(read_all(v, "/Auto"), std::string("new"));
    delete hold;
    CHECK_EQ(v.commit(), 0u);
    CHECK_EQ(on_disk(t.p / "save" / "Auto"), std::string("new"));
    CHECK_EQ(on_disk(t.p / "save" / "Global"), std::string("new global"));
    CHECK(!stdfs::exists(t.p / "save.commit"));
    nxrt::modnotice::reset_for_tests();
}

// A save refused while an earlier one is decided but not finished: the earlier one is finished whole, and nothing of the refused one is in
// it, also when it still can't be finished at the time of the refusal.
NXTEST(refused_save_leaves_an_unfinished_commit_whole) {
    for (const bool held_longer : {false, true}) {
        TempDir t(held_longer ? "keptbad2" : "keptbad1");
        {
            Volume v(t.root("save"), true, false, 0);
            first_save(v);
            CHECK(put(v, "/Auto", "second", false));
            CHECK(put(v, "/Global", "second global", false));
            Hold hold(t.p / "save" / "Auto", kShareNoDelete);
            CHECK(v.commit() != 0);                                  // decided; Global moved, Auto not
            CHECK_EQ(read_all(v, "/Auto"), std::string("second"));
            CHECK(put(v, "/Global", "third global", false));
            std::shared_ptr<VFile> f;
            CHECK_EQ(v.open_file("/Auto", kModeWrite | kModeAppend, &f), 0u);
            CHECK_EQ(f->write(0, "thi", 3), 0u);
            void* none = VirtualAlloc(nullptr, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_NOACCESS);
            CHECK(f->write(3, none, 3) != 0);
            VirtualFree(none, 0, MEM_RELEASE);
            f.reset();
            if (!held_longer) hold.release();
            CHECK(v.commit() != 0);
            CHECK_EQ(read_all(v, "/Auto"), std::string("second"));
            CHECK_EQ(read_all(v, "/Global"), std::string("second global"));
        }
        Volume v(t.root("save"), true, false, 0);
        CHECK_EQ(on_disk(t.p / "save" / "Auto"), std::string("second"));
        CHECK_EQ(on_disk(t.p / "save" / "Global"), std::string("second global"));
        CHECK(!stdfs::exists(t.p / "save.commit"));
        nxrt::modnotice::reset_for_tests();
    }
}
