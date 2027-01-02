// SPDX-License-Identifier: GPL-3.0-or-later
// The Fire Emblem: Fortune's Weave game module (docs/GAME_BOUNDARY.md): what the game-independent base needs to run this title, as one
// nxrt::game::Info. Libraries (games/ObeliskChamber/CMakeLists.txt), each a superset of the one before:
//   nxrt_game_ObeliskChamber_data   identity, file names (pure data)        the launcher           nxrt_register_game_ObeliskChamber_data()
//   nxrt_game_ObeliskChamber_core   + title facts (needs nxrt)              the tests              nxrt_register_game_ObeliskChamber_core()
//   nxrt_game_ObeliskChamber        + play-mode hooks (needs nxrt_gfx)      ObeliskChamber.exe              nxrt_register_game_ObeliskChamber()
// Play mode: the 60 fps option and the game clock log (ObeliskChamber_play.cpp), the button glyphs (ObeliskChamber_prompts.cpp); no timestep or probes yet. The game exe
// (game-build/fefw/fefw_main.cpp) calls nxrt_register_game_ObeliskChamber() before nxrt::init().
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>

#include "nxrt/game.h"

struct Ctx;   // nxrt/abi.h: the guest registers

void nxrt_register_game_ObeliskChamber();
void nxrt_register_game_ObeliskChamber_core();
void nxrt_register_game_ObeliskChamber_data();

namespace nxrt::play {
class GameHost;
class UiHost;
struct Settings;
}  // namespace nxrt::play
namespace nxrt::gfx {
class Overlay;
}

namespace nxrt::games::ObeliskChamber {
const game::Info& data_info();     // ObeliskChamber_data.cpp
const game::Info& core_info();     // ObeliskChamber_core.cpp
const game::Info& full_info();     // ObeliskChamber_game.cpp

// ObeliskChamber_play.cpp
void play_install(uint64_t base, play::GameHost* host, const play::Settings& s);
void own_scene_install(uint64_t base);
void own_scene_check();   // once the lifted functions have been registered
void play_remove();
// The game's clock against real time over the last few seconds (sampled once a second) and the frame-rate options read at start.
struct ClockInfo {
    bool valid = false;
    double rate = 0;          // 1.000 = the right speed
    int window_s = 0;         // seconds the rate covers
    int target = 0, display = 0;
    float step = 0;           // the last step, frames of 1/59.94 s
    int period_s = 0;         // [fefw] clock_log in force (0 = no log lines)
    bool fps60 = false, fps120 = false, fps240 = false, smooth = false;
};
ClockInfo clock_info();
void set_clock_log(int period_s);   // live

// ObeliskChamber_realstep.cpp: [fefw] real_step (off by default), the time manager's real step for 60 / target at the game's per-frame sites
void realstep_install(uint64_t base);
void realstep_remove();

// ObeliskChamber_frame.cpp: per-frame amounts kept at their real speed at 60 and 120 fps ([fefw] frame_fixes, frame_fixes_skip)
void frame_install(uint64_t base);
void frame_step(float step, int target);   // once per frame (the time manager's step, frames of 1/59.94 s; the target frame rate)
void frame_set_enabled(bool on);           // live
struct FrameFixInfo {
    bool installed = false, on = false, quake = false;
    float scale = 1.0f;                    // the frame's share of a 1/30 s step (1 = the game's own values)
    int native = 0;                        // the target the game asked for last (30 gameplay, 60 menus; 0 none seen)
    static constexpr int kGroups = 9;
    uint64_t applied[kGroups] = {};        // values changed, per group (frame_group_name)
    uint64_t quake_held = 0;               // quake blocks held to 30 Hz
};
FrameFixInfo frame_info();
const char* frame_group_name(int g);

// ObeliskChamber_detail.cpp: [fefw] reflections / ambient_occlusion / crowd_detail / scenery_detail, edits of the game's graphics settings
// files as the RomFS is set up (play mode install, before the game starts; applies at the next start)
void detail_install();
inline bool detail_corners = true;    // fixed at startup, also for the offline scene reader
inline uint32_t detail_water_limit = 128;   // maximum steps per reflection ray
std::string detail_summary();      // "" when nothing is changed
void shake_install(uint64_t base);  // [fefw] camera_shake (ObeliskChamber_shake.cpp): the camera shake hooks
void shake_live();                  // re-read [fefw] camera_shake (Recomp Options)
void shake_remove();

// ObeliskChamber_menu.cpp: the F1 menu (GamePlay::settings_menu)
void settings_menu(play::UiHost& host, gfx::Overlay& overlay);
void menu_remember_start(play::UiHost& host);
enum class PicturePage { None, Hdr, Picture, Filter, ColourBlind, Strength };
int picture_count(PicturePage page);
const char* picture_label(PicturePage page, int offset);
bool menu_open_picture(PicturePage page, int offset);

// ObeliskChamber_res.cpp: [fefw] output / render_ratio / render / shadow_size / quality (the render configs, notes/resolution.md)
// The render thread only requests steps. The main thread applies the latest one between game frames.
struct DynamicScale {
    void request(float scale) { pending.store(scale, std::memory_order_relaxed); }
    float current() const { return active.load(std::memory_order_relaxed); }
    bool begin_frame() {
        if (!pending.load(std::memory_order_relaxed)) return false;
        active.store(pending.exchange(0, std::memory_order_relaxed), std::memory_order_relaxed);
        return true;
    }

private:
    std::atomic<float> pending{0}, active{1};
};
// F1 and Recomp Options may both edit settings before the next frame. Preserve any forced rebuild
// and take only the last on/off selection.
struct ResolutionChanges {
    enum Edit : unsigned { None = 0, Size = 1, Force = 2 };
    void request(bool force) { pending.fetch_or(force ? Force : Size); }
    void toggle(bool on) { enabled.store(on ? 1 : 0); }
    Edit take_edit() {
        if (!pending.load(std::memory_order_relaxed)) return None;
        return pending.exchange(0) & Force ? Force : Size;
    }
    int take_toggle() { return enabled.load(std::memory_order_relaxed) < 0 ? -1 : enabled.exchange(-1); }

private:
    std::atomic<unsigned> pending{0};
    std::atomic<int> enabled{-1};
};
void res_install(uint64_t base);
void res_dynres_install();           // after the scene hooks have been accepted or refused
void res_keep_depth_pass();          // the scene's early depth pass runs in every render config, also in the smaller ones that leave it out. After res_install, before the game asks for its scale
// Both menus request changes. Only res_frame writes to the game.
void res_live_apply(bool force);     // [fefw] render_ratio, shadow_size, quality were written; force: rebuild though the size is the same
void res_frame();                    // main thread: pending dynamic steps and the second half of a forced rebuild
bool res_dynres_live(bool on);       // [nvn] dynres; false: it cannot run (no [fefw] output)
void play_set_rate(int fps);         // 30, 60, 120 or 240 (testing)
void play_set_smooth(int mode);      // -1 auto, 0 off, 1 on
// The render-target pool's allocator was given room past the pool ([fefw] rt_pool_overflow_mb): renders above half of a 2160p output fit.
bool res_rt_pool_extended();
bool res_host_scaling();
void res_session_for_test(uint64_t base, bool depth_pass);   // the game's main is at base and nothing was changed in it yet. 0: there is none
bool res_rebuild_steps();
// Next start, including the pool limit and the host dynamic resolution cut. Zero output means the game picks a profile.
struct RenderSize {
    int output_w = 0, output_h = 0, render_w = 0, render_h = 0;
    bool capped = false, mismatch = false, host = false;
};
RenderSize res_preview(bool extended);
// ObeliskChamber_crowd.cpp: [fefw] npc_distance scales the hub crowd's NPC model limit, display distance and draw budget (1 = the game's own:
// nothing installed). Installed from play_install, removed from play_remove.
void crowd_install(uint64_t base);
// The game's file cache (ObeliskChamber_filecache.cpp): a "file cache" line every [fefw] file_cache_log seconds, and [fefw] file_cache_mb.
void filecache_install(uint64_t base);
uint64_t filecache_used_bytes();     // 0 before the game's set-up or when the build does not match
uint64_t filecache_budget_bytes();
void crowd_remove();

// ObeliskChamber_camera.cpp: [fefw] camera_speed_pad / camera_speed_mouse, the camera's turn speed on top of the game's own (1 = the game's
// own: nothing hooked). Installed from play_install, removed from play_remove; camera_live reads both keys again and applies them at once.
void camera_install(uint64_t base);
void camera_set_speed(double pad, double mouse);
void camera_live();
void camera_remove();

// ObeliskChamber_wide.cpp: outputs wider than 16:9 ([fefw] ultrawide; hooks after Kompas9's ultrawide patch). res_install calls wide_install with
// the output it gives the game; nothing is installed unless that output is wider than 16:9.
std::string wide_mode();                             // [fefw] ultrawide: "auto" or "off"
bool wide_aspect(int w, int h);                      // wider than 16:9 (by more than 1 %)
void wide_install(uint64_t base, int out_w, int out_h);
void portrait_install(uint64_t base);                // [fefw] portrait_full (talk portraits wider on wide outputs)
void wide_remove();
struct WideInfo {
    bool active = false;
    int out_w = 0, out_h = 0;
    float k = 1.0f;                                  // the output's width over a 16:9 picture's of the same height
    float ptr_reach = 0.0f;                          // UI units the game pointer may go past each 16:9 edge ([fefw] ultrawide_hud)
    static constexpr int kCounters = 22;
    uint64_t counts[kCounters] = {};                 // times each hook did its work
    const char* names[kCounters] = {};
};
WideInfo wide_info();

// ObeliskChamber_mouse.cpp: the game's own Joy-Con 2 mouse controls, read for the log, the tests and the F1 menu
struct MouseInfo {
    bool valid = false;
    bool mode = false;                 // the game is in its mouse controls
    bool manual = false;               // turned on with SL + SR (the manual switching setting)
    bool allowed = false, enabled = false;
    int32_t dx = 0, dy = 0;            // the game's movement this frame (pointer units)
    int32_t cursor_x = 0, cursor_y = 0;   // the game's pointer, 1920 x 1080
    float cfg[5] = {};                 // +0xc8..+0xd8: seconds to switch on, movement threshold (squared), two motion thresholds, seconds to switch off
    uint64_t frames = 0, frames_mouse = 0, entries = 0, exits = 0;
};
void mouse_install(uint64_t base);
void mouse_frame();                    // main thread, once per frame
MouseInfo mouse_info();

// ObeliskChamber_sysmenu.cpp: a "Recomp Options" entry under System in the game's + menu that opens the F1 menu ([fefw] system_menu_entry)
void sysmenu_install(uint64_t base);
void sysmenu_frame();                  // main thread, once per frame
// ObeliskChamber_menu.cpp: the next time the overlay shows, it is the quit prompt (Yes exits as the F1 menu's Quit game does, No / B
// closes it) instead of the settings menu. From the System menu's Quit Game entry ([fefw] system_menu_quit).
void menu_ask_quit();
// ObeliskChamber_msg.cpp: our messages in the game's message files (the dialogs' file, every language), so the game's own dialogs show
// our text. msg_install before the game's file system is set up; msg_ready once a file got them.
constexpr const char* kSortSlotMid = "MID_ObeliskChamber_SortSlot";
constexpr const char* kSortDateMid = "MID_ObeliskChamber_SortDate";
constexpr const char* kNotesMid = "MID_ObeliskChamber_Notes";
constexpr const char* kLoadMid = "MID_ObeliskChamber_Load";
constexpr const char* kQuitMid = "MID_ObeliskChamber_Quit_Confirm";
void msg_install();
bool msg_ready();
// ObeliskChamber_optmenu.cpp: the recomp's settings as a screen of the game's own Options class, opened by that entry ([fefw] native_options)
void optmenu_install(uint64_t base);
void optmenu_frame();                  // main thread, once per frame
// Native HDR uses the game's own 0..10 UI slider. Only the game thread calls its callbacks.
struct UiBrightness {
    int level = -1;   // unavailable until the game has loaded the option
    uint64_t revision = 0;
};
UiBrightness native_ui_brightness();
void set_native_ui_brightness(UiBrightness from, int level);
bool optmenu_open(::Ctx* c, uint64_t item);   // from the entry's ACall; false: not available (the F1 menu is used)
// The game's own yes / no dialog asking kQuitMid over the menu of `item` (No chosen at first); Yes ends the game as the F1 menu's Quit game
// does. From the Quit Game entry's ACall, which then answers 12 (a dialog is up). False: not available (the overlay's prompt is used).
bool optmenu_ask_quit(::Ctx* c, uint64_t item);
// A pick list on that screen class: up to three tabs (L / R), `count` rows, each on one tab with a label and a describing value, a help
// line, and pick(c, row) on A. pick answers what the list does next: 3 closes it, 12 leaves it waiting under a dialog the pick opened,
// 13 keeps it open and redraws the row's value, 0 does nothing more. The callbacks run on the game's main thread and write UTF-8 into `out`.
struct OptList {
    int pages = 1;
    const char* titles[3] = {};        // the tabs' names (under 23 bytes each)
    int count = 0;
    int (*page)(int row) = nullptr;    // the row's tab; nullptr: all on the first
    void (*label)(int row, char* out, size_t n) = nullptr;
    void (*value)(int row, char* out, size_t n) = nullptr;
    void (*help)(int row, char* out, size_t n) = nullptr;
    uint32_t (*pick)(::Ctx* c, int row) = nullptr;   // on the game thread, inside the row's A handler
    void (*back)() = nullptr;          // B on a row: the list is closing
    bool (*dirty)() = nullptr;         // true while the rows' values may have changed: they are drawn again (a few times a second)
    int (*side)(::Ctx* c, int row, int dir) = nullptr;   // left (-1) / right (+1) on a row, on the game thread: nonzero = its value changed
    bool (*sorted_by_date)(int row) = nullptr;  // current order on this tab
    bool (*sort)(int row) = nullptr;  // X changes the display order and requests a redraw
    void (*y)(int row) = nullptr;      // Y on the current row (no prompt over the list), once per press, on the game thread
    bool (*close)() = nullptr;         // asked each frame while no prompt (or step after one) is over the list: true closes it
    void (*report)(::Ctx*, int, uint64_t) = nullptr;   // save file layout, draws into a native row part
    enum class FileMenu { Save, Load, Delete };
    FileMenu file_menu = FileMenu::Save;  // Load and Delete open from the title with no New Save File row
    uint64_t fn[5] = {};               // internal: the tab label function object
};
bool optmenu_list_ready();
bool optmenu_open_list(::Ctx* c, uint64_t item, const OptList& list);
void optmenu_close_list(::Ctx* c);      // closes the open list as B on a row does
bool optmenu_prompt_up();               // a prompt a pick opened, or a step after it, is still over the list (any thread)
void optmenu_release_help();            // a Load from the list goes ahead: give back the details box block our menus hold ([fefw] help_unblock)
// ObeliskChamber_saveslot.cpp: several copies of the game's save folder ("000", "001", ...) chosen from the game's own Continue, New Game, Delete Save
// and Save entries ([fefw] save_slots, [fefw] save_slot)
// The game recycles one extra item during scrolling. All dimensions are in the native 1080p layout.
namespace save_layout {
constexpr int visible = 3, parts = visible + 1;
// Common_DialogSave's SaveBg, with the same uniform scale on both tabs.
constexpr float native_width = 1000.f, native_height = 370.f, scale = .7f;
constexpr float width = native_width * scale + 10.f, height = native_height * scale + 7.f;
constexpr float gap = 6.f, new_file = 72.f;
constexpr float viewport = new_file + visible * (height + gap);
constexpr float report_y = -230.f * scale, text_x = 42.f, label_y = -42.f, note_y = -85.f;
}
void save_layout_install();
bool save_layout_ready();
void saveslot_install(uint64_t base);
void saveslot_frame();                 // main thread, once per frame
bool saveslot_dir(std::string* out);   // the host folder (UTF-8) of the slot in use (empty before the game's first save access or without slots); false: busy, try later
std::string saveslot_route_name(const std::string& code);   // a route code's name in the game's language, read from its RomFS; the code when none
uint64_t saveslot_writes();            // how many writes the game made to its save so far (any thread)
// Tests (games/ObeliskChamber/tests): a Save to slot `target` while slot `active` is in use, in the slot folder `root` (UTF-8), as the
// game's next save write runs it (no game, no mounted save); the slot the save went to (empty, nothing done, while an ini is loaded).
// The module's own state is put back after.
std::string saveslot_save_to_for_tests(const std::string& root, const std::string& active, const std::string& target, bool commit = true, int count = 50);
std::string saveslot_aux_for_tests(const std::string& root, const std::string& slot, const char* name, const char* contents = nullptr, bool commit = true);
std::string saveslot_order_for_tests(const std::string& root, bool by_date);
std::string saveslot_preferred_for_tests(const std::string& root);
bool save_idle();                     // no save or load of the game is running (ObeliskChamber_saveslot.cpp)
struct SaveHeader {
    int route = 0, part = 0, chapter = 0, hours = 0, minutes = 0;
};
bool saveslot_header(const std::string& file, SaveHeader* out);   // a save file's header (path UTF-8), opened so the game's commit can rename
// ObeliskChamber_achieve.cpp: achievements in RecompLauncher ([fefw] achievements): story events from the save files and the game's variables, the now-playing line
void achieve_install(uint64_t base);
void achieve_frame();                  // main thread, once per frame
void achieve_remove();
// ObeliskChamber_modmenu.cpp: the title's DLC entry reads "DLC / Mods" and opens a list of the mods folder with an on / off switch per mod
// ([fefw] mod_menu)
void modmenu_install(uint64_t base);
void modmenu_frame();                  // main thread, once per frame

// ObeliskChamber_prompts.cpp: the button glyphs of the game's text follow the controller in use ([prompts] style; notes/prompts.md)
void prompts_install(play::GameHost* host);
void prompts_remove();
void prompts_frame();      // main thread, once per frame (GamePlay::frame)
}  // namespace nxrt::games::ObeliskChamber
