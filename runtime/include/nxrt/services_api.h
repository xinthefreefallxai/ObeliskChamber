// SPDX-License-Identifier: GPL-3.0-or-later
// Cross-service and host-facing entry points of the service library (S3c): what one service asks of another, and what the PC
// layers (window focus, settings UI) call to change console state. Implemented in the .cpp of the service named in each comment.
#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include <utility>

struct Ctx;          // the lifted code's register state (nxrecomp/ctx.h)
struct NxModList;    // nxrt/mod_api.h
struct NxModFile;    // nxrt/mod_api.h

namespace nxrt::services {

// ---- fs (fs.cpp): save data backend used by am (EnsureSaveData ...) and the fsp-srv commands ---------------------------------------
// A user id is the 128-bit nn::account::Uid as two u64 halves in memory order: the first u64 (uid[0]) is "hi", the second is "lo" (profile().user_uid_hi / _lo).
// Results are Horizon result codes (0 = success; the module-2 fs results otherwise).
namespace fsapi {
// Creates the account save data of the title for `uid` when it does not exist (size and journal from the profile). *created tells which.
uint32_t ensure_account_save(uint64_t uid_hi, uint64_t uid_lo, bool* created);
// Size and journal size of the account save data (the values nn::fs::GetSaveDataSize reports); the fs "path not found" result when absent.
uint32_t account_save_size(uint64_t uid_hi, uint64_t uid_lo, int64_t* size, int64_t* journal);
}  // namespace fsapi

// ---- am (am.cpp): console state changes from the host --------------------------------------------------------------------------------
// Each call queues the matching AppletMessage for the guest (it sees them through ICommonStateGetter::ReceiveMessage, with the message
// event signalled) and updates the state the getters report.
namespace amctl {
void set_docked(bool docked);          // OperationModeChanged (30) + PerformanceModeChanged (31); GetOperationMode/GetPerformanceMode follow
void set_focus(bool in_focus);         // FocusStateChanged (15); GetCurrentFocusState: 1 = InFocus, 2 = OutOfFocus
bool docked();
bool in_focus();
}  // namespace amctl

// ---- the software keyboard library applet (am.cpp, swkbd_prompt.cpp) ---------------------------------------------------------------
// Where the keyboard's text comes from, in order: [applet] swkbd_text when set (test runs: NXRT_APPLET_SWKBD_TEXT); else the on-screen
// keyboard when enabled (drawn by the overlay inside the game window; the play layer enables it when there is an overlay); else the initial
// text the game gave; else "Player".
namespace swkbdui {
struct Request {
    std::string title;        // the window title (the game's name)
    std::string header, sub, guide, ok_text, initial;   // UTF-8, from the keyboard config and work buffer
    uint32_t max_len = 0;     // characters, 0 = no limit
    uint32_t min_len = 0;
    bool password = false;
};
void enable_prompt(bool on);
bool prompt_enabled();
// Posts the question and waits until the keyboard answers it. True with *text set on OK, false on cancel. Any thread but the one drawing.
bool ask(const Request& r, std::string* text);
// For the keyboard: the open question's id (0 = none), with *r set when there is one; answer() closes it (a stale id is ignored).
uint64_t pending(Request* r);
void answer(uint64_t id, bool ok, const std::string& text);
}  // namespace swkbdui

// ---- vi (vi_nv.cpp)----------------------------------------------------------------------------------------------------------------
namespace viapi {
// A new readable handle of the display's 60 Hz vsync event (starts the vsync thread on first use); 0 when no handle is left. For the
// Switch 2 nn::vi functions that answer on the host (core/switch2.cpp).
uint32_t display_vsync_handle();
}

// ---- code mods (mods_dll.cpp, nxrt/mod_api.h) ------------------------------------------------------------------------------------
namespace modapi {
// Loads the exefs/*.dll of the installed mods and calls their nxmod_init (once; later calls do nothing). base = main's guest address,
// frame_update = the game's frame boundary relative to base (GamePlay::frame_update; 0 = no frame calls). Play mode start, main thread.
void load_dll_mods(uint64_t base, uint64_t frame_update);
// The file edits code mods registered (edit_file), for the RomFS image as it is built (fs.cpp). wants: some mod edits this image path
// ("/GameData/Job.bin"). edit: runs the editors on the file's bytes; true when one of them replaced them. The first call of either
// closes registration: edit_file answers 0 afterwards.
// zstd for the mods (zstd_decompress / zstd_compress of the interface): the library is linked with the graphics half, which hands its
// functions over before load_dll_mods. Signatures as in nxrt/mod_api.h. Without them the two interface functions answer -1.
struct ModCodec {
    int64_t (*zstd_decompress)(const void* src, uint64_t src_size, void* dst, uint64_t cap) = nullptr;
    int64_t (*zstd_compress)(const void* src, uint64_t src_size, void* dst, uint64_t cap, int level) = nullptr;
};
void set_codec(const ModCodec& c);
// The list screen of the interface's version 4 (open_list): the game module that has one hands its opener over when it is installed.
// Without one open_list answers 0.
using ListOpener = int (*)(::Ctx* c, uint64_t item, const ::NxModList* list);
void set_list_opener(ListOpener fn);
int open_list(::Ctx* c, uint64_t item, const ::NxModList* list);   // what the interface's open_list calls
bool file_edit_wanted(const std::string& image_path);
// Hook sites (a mod's exefs/*.sites, built in by Set up): how many sites the mod in mod_dir lists for this game build that the running
// ObeliskChamber.exe was not lifted with (0 = all there); -1 when the build's own list (<exe>.sites) is unknown. Any thread.
int sites_missing(const std::string& mod_dir);
// What the overlay shows on screen at start about code mods (installed mods whose sites are missing): lines, "" for nothing.
std::string notice();
bool file_edit_run(const std::string& image_path, std::vector<uint8_t>& data);
// Merged DLL edits (Fateloom, github.com/xinthefreefallxai/Fateloom, core/src/folder.rs):
// - [mods] capture_edits_to = <folder> (a merger run, normally from --capture-edits): RomFS mods are not laid; each code mod's edit_file
//   runs alone on the game's own file, and what it writes is saved as <folder>/<mod folder>/<DLL file>/romfs/<image path>, with
//   <folder>/dll_edits.tsv listing them in the order the edits run (order, mod folder, DLL file, DLL fingerprint, image path,
//   "steady" or "changes"). Each edit is run twice on the same bytes ("changes": the two files differ), and where two or more
//   code mods are offered a file their edits are also run one after the other as in play, saved as
//   <folder>/_together/romfs/<image path>. So in a capture run an edit_file callback is called up to three times for a file.
//   The process then ends (capture_finish).
// - A mod folder made by the merger may hold dll_edits.tsv (mod folder, DLL file, image path, DLL fingerprint): those DLL edits are
//   already in its merged copy of the file, so the DLL's edit of that file is skipped. A merged mod whose DLL was updated since is
//   left out as a whole before that (merged_mod_stale), so its rows are never added twice.
//   The copy of a DLL's edit is <folder>/<mod folder>/<DLL file>/romfs/<image path> (two DLLs of one mod each get their own).
//   A row counts only while its merged mod is the one whose copy of the file the game uses (set_romfs_order); a row whose DLL is not
//   loaded any more is reported (log and notice) once the edits close, since the merged file still holds that DLL's rows.
bool capturing_edits();
// A merged mod (a folder with merged_by_obelisk_modmerge.txt beside `romfs`) that no longer fits the installed mods: a mod it was made
// from is gone or switched off, a mod with files was added, a mod's copy of a merged file is other bytes than were merged, a DLL
// whose edits it holds is not loaded or is another build, or its last merge stopped part-way. fs.cpp leaves such a mod out for this
// start (merged_mod_left_out says so in the log and on screen): the other mods' own files and every DLL edit are then used as
// without a merge, however the game was started. Not seen here (the merger's refresh sees them): a code mod's settings files, the
// game's own files, and a mod that has only romfslite/ or romfs_ext/. `romfs_mods`: (name, romfs/ folder) of every installed mod.
bool merged_mod_stale(const std::string& name, const std::string& romfs, const std::vector<std::pair<std::string, std::string>>& romfs_mods,
                      std::string* why);
void merged_mod_left_out(const std::string& name, const std::string& why);
// After the RomFS image is built (ok) or failed to build: when capturing, writes the list and ends the process; else nothing.
void capture_finish(bool ok);
// The RomFS mods in the order they are laid (the later replacing the earlier, so the last that has a file wins it). fs.cpp, before the
// image is built: (mod name, its romfs/ host folder, empty when it has none).
void set_romfs_order(const std::vector<std::pair<std::string, std::string>>& mods);
// A file edit of the runtime or the game module itself (not a mod), with the same NxModFile interface: match gets the image path in lower
// case ("/graphics/settings/x.set") and says whether fn edits it. Runs before the code mods' edits of the same file. Register before the
// RomFS image is built (play mode install); false when it is too late.
bool add_runtime_edit(const char* owner, bool (*match)(const std::string& key), void (*fn)(const NxModFile* file, void* user), void* user);
}  // namespace modapi

// ---- acc (acc.cpp) ----------------------------------------------------------------------------------------------------------------
namespace accapi {
void user_uid(uint64_t* hi, uint64_t* lo);   // the one local user (profile())
}

}  // namespace nxrt::services
