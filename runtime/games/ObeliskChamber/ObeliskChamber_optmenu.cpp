// SPDX-License-Identifier: GPL-3.0-or-later
// Fire Emblem: Fortune's Weave: the recomp's settings as a screen of the game's own ([fefw] native_options, default on). "Recomp Options"
// under + > System (ObeliskChamber_sysmenu.cpp) opens a second copy of the game's Options screen whose rows and tabs are ours: Display, Graphics,
// Frame Rate, Audio, Accessibility ([fefw] options_accessibility_tab; the game's tab bar has room for four, narrow_tabs makes five fit).
// No lifted-code site is needed: everything goes through the game's vtables.
//
// The game's Options screen (main of update 131072, 1.2.0's in ObeliskChamber_build.h; names after the community decompilation's, addresses are 131072's):
//   create                0x16a3f80(parent, 0, flag)  allocates the menu (0x440 bytes, class ProcConfigMenu, vtable 0x20ba658, 143 slots), sets its
//                         three tabs (PageTab at +0x290: last index, index, previous) and the per-tab cursor vectors (+0x310, +0x328: one
//                         int per tab), makes the process, then calls slot 128 (builds the rows) and slot 129 (shows the current tab's rows)
//   slot 128  0x16a4a00   one item per entry of the table at +0x428 (count +0x430): allocate, fill, BasicMenu::AddItem
//   slot 129  0x16a5840   keeps the items whose entry's first byte is the tab's page (page = tab index when the order vector +0x2a0 is empty)
//   slot 84   0x16a4620   OnInit: the tab bar ("L_PageTab") gets its labels from a std::function (page -> std::string) through
//                         PageTab::SetupText 0x171aec0(tab, weak part, function, input layer = slot 24, 4, 5); the game's function reads a
//                         table of three message ids, so a fourth tab needs ours
//   slot 88   0x16a4710   the help line: "L_InfoTxt/T_Txt" of the menu's layout (+0x350) = the message of the current item's (+0x150) entry
//   slot 114  0x16a48e0   minus: "reset the game's options?"            slot 142  0x16a5940  key help (adds Reset and ItemChange)
//   a choice row          class ListMenuItem, 0x90 bytes, vtable 0x20bb2a8 (71 slots): +0x50 = 1, +0x51 = 1, +0x52 = 1, +0x58 = its entry,
//                         +0x60 = 1 (decidable), +0x78 / +0x80 = weak "L_Base" part (set by slot 16), +0x88 = 0 (text, not a gauge),
//                         +0x8c = the game's setting id. Slot 2 GetText (the label), 39 next value, 40 previous value (both: (item, wrap)
//                         -> changed; A calls 39 with wrap), 55 redraw (calls 70), 70 writes the value's name to "T_Txt"
//   text                  0x1594ed0(layout, pane, utf8) sets a text box to a plain string (0x1594de0 is the same by message id)
//
// So: slot 128 of the game's menu vtable points at a thunk. Opened from our entry, it gives the new menu a vtable of ours (a copy with slots
// 84, 88, 114 and 142 replaced), its tabs past the game's three, and one ListMenuItem per row below with a vtable of ours (a copy with slots 2, 39, 40 and 70
// replaced), so labels, values and help are plain strings and the values are the recomp's. Opened by the game, the thunk runs the game's.
// Every row is a choice row: numbers step through fixed values.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <iterator>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "ObeliskChamber_game.h"
#include "ObeliskChamber_build.h"
#include "ObeliskChamber_framerate.h"
#include "ObeliskChamber_presets.h"
#include "extras/temporal.h"   // temporal_ffx_version_changed (FSR Version)
#include "nxrt/abi.h"
#include "nxrt/audio_post.h"
#include "nxrt/audio_sink.h"
#include "nxrt/config.h"
#include "nxrt/host_device.h"
#include "nxrt/dispatch.h"
#include "nxrt/extras.h"
#include "nxrt/input_source.h"
#include "nxrt/kernel.h"
#include "nxrt/log.h"
#include "nxrt/memory.h"
#include "nxrt/nvn_backend.h"
#include "nxrt/mod_api.h"
#include "nxrt/mod_notice.h"
#include "nxrt/platform.h"
#include "nxrt/services_api.h"
#include "play_selftest.h"   // play::exit_process (Quit Game)
#include "play_types.h"
#include "play_ui.h"

namespace nxrt::games::ObeliskChamber {
namespace {
constexpr const char* kTag = "fefw.optmenu";
// functions
const auto& kCreate = g_build.optmenu.kCreate;
const auto& kBuild = g_build.optmenu.kBuild;
const auto& kOnInit = g_build.optmenu.kOnInit;
const auto& kHelp = g_build.optmenu.kHelp;
const auto& kMinus = g_build.optmenu.kMinus;
const auto& kKeyHelp = g_build.optmenu.kKeyHelp;
const auto& kAllocate = g_build.optmenu.kAllocate;
const auto& kAddItem = g_build.optmenu.kAddItem;
const auto& kVecAppend = g_build.optmenu.kVecAppend;
const auto& kGetPart = g_build.optmenu.kGetPart;
const auto& kSetupText = g_build.optmenu.kSetupText;
const auto& kReleaseWeak = g_build.optmenu.kReleaseWeak;
const auto& kSetText = g_build.optmenu.kSetText;
const auto& kFindAlign = g_build.optmenu.kFindAlign;
const auto& kAlignUpdate = g_build.optmenu.kAlignUpdate;
const auto& kArrow = g_build.optmenu.kArrow;
// The value box's two arrows (panes L_ArrowL / L_ArrowR, with their key glyphs): 0x15a50f0(part, visible), as the game's own value-row
// setup (0x15a45e0) hides them on a row whose value can't change.
const auto& kArrowsShow = g_build.optmenu.kArrowsShow;
bool g_arrows_ok = false;
const auto& kMapNotify = g_build.optmenu.kMapNotify;
const auto& kItemNext = g_build.optmenu.kItemNext;
const auto& kItemPrev = g_build.optmenu.kItemPrev;
const auto& kItemValue = g_build.optmenu.kItemValue;
const auto& kTabInvoke = g_build.optmenu.kTabInvoke;
// data
const auto& kHeapGot = g_build.optmenu.kHeapGot;
const auto& kVtMenu = g_build.optmenu.kVtMenu;
const auto& kVtList = g_build.optmenu.kVtList;
const auto& kVtTabFn = g_build.optmenu.kVtTabFn;
const auto& kMapInfo = g_build.optmenu.kMapInfo;
const auto& kUiCount = g_build.optmenu.kUiCount;
const auto& kStrTxt = g_build.optmenu.kStrTxt;
const auto& kStrInfoTxt = g_build.optmenu.kStrInfoTxt;
const auto& kStrInfo = g_build.optmenu.kStrInfo;
const auto& kStrPageTab = g_build.optmenu.kStrPageTab;
const auto& kStrResetMid = g_build.optmenu.kStrResetMid;
// layouts
constexpr int kItemSlots = 71, kTabFnSlots = 9;
const auto& kMenuSlots = g_build.menu.kMenuSlots;
constexpr int kMSlotLayer = 24;
const auto& kMSlotOnInit = g_build.menu.kMSlotOnInit;
const auto& kMSlotHelp = g_build.menu.kMSlotHelp;
const auto& kMSlotMinus = g_build.menu.kMSlotMinus;
const auto& kMSlotBuild = g_build.menu.kMSlotBuild;
const auto& kMSlotKeyHelp = g_build.menu.kMSlotKeyHelp;
constexpr int kISlotCursor = 9;
constexpr int kISlotText = 2, kISlotNext = 39, kISlotPrev = 40, kISlotRedraw = 55, kISlotReady = 58, kISlotValue = 70, kFSlotInvoke = 6;
const auto& kMenuCurrent = g_build.menu.kMenuCurrent;
const auto& kMenuTab = g_build.menu.kMenuTab;
const auto& kMenuCursorA = g_build.menu.kMenuCursorA;
const auto& kMenuCursorB = g_build.menu.kMenuCursorB;
const auto& kMenuLayout = g_build.menu.kMenuLayout;
const auto& kMenuCount = g_build.menu.kMenuCount;
constexpr uint64_t kItemBytes = 0x90, kItemEntry = 0x58, kItemDecidable = 0x60, kItemBase = 0x78, kItemSetting = 0x8c;

uint64_t g_base = 0;
bool g_on = true, g_ready = false, g_failed = false;
// Two screens are made from the class: the options (g_mvt, g_ivt) and a pick list for the save slots (g_mvt2, g_ivt2: ObeliskChamber_saveslot.cpp).
enum { kScreenNone, kScreenOptions, kScreenList };
int g_pending = kScreenNone;         // our entry is inside the game's create call: the menu it builds is ours
// kMenuSlotsMax (ObeliskChamber_build.h): kMenuSlots in the build with the most; the copies below use the first kMenuSlots
uint64_t g_mvt[2 + kMenuSlotsMax] = {}, g_ivt[2 + kItemSlots] = {}, g_fvt[2 + kTabFnSlots] = {};
uint64_t g_mvt2[2 + kMenuSlotsMax] = {}, g_ivt2[2 + kItemSlots] = {};
uint64_t g_scroll_vt[2 + 24] = {}, g_header_vt[2 + 17] = {};
OptList g_list;                      // the pick list being shown
constexpr int kListMax = 3003;       // Save, Load, and up to 1000 autosaves plus a legacy Auto
constexpr int kListPages = 3;        // the tab bar's own count: no more cursor slots needed
const auto& kBaseNext = g_build.optmenu.kBaseNext;   // BasicMenuItem's own slots 39 / 40: no value, no change
const auto& kBasePrev = g_build.optmenu.kBasePrev;
constexpr int kISlotACall = 25, kISlotBCall = 26, kISlotUpdate = 18;
// The game's reset prompt (slot 114, 0x16a48e0): 0x878e20(menu, &message id, &yes, &no, &empty) with std::function objects whose first
// word is their vtable; "yes" (vtable 0x20bad10) holds the menu at +8 (not read any more), "no" (0x20bad90) holds nothing. Ours is the same prompt with a "yes"
// of our own: a copy of that vtable whose invoke (slot 6) and the two clones (slots 2 and 3, which write the vtable) are thunks.
const auto& kPrompt = g_build.optmenu.kPrompt;
const auto& kVtResetYes = g_build.optmenu.kVtResetYes;
const auto& kVtResetNo = g_build.optmenu.kVtResetNo;
const auto& kStrResetAsk = g_build.optmenu.kStrResetAsk;
constexpr int kFSlotCloneNew = 2, kFSlotCloneAt = 3;
uint64_t g_yvt[2 + 9] = {};              // "yes" of the reset prompt (kTabFnSlots slots)
uint64_t g_yes_new = 0, g_yes_at = 0;    // the game's own clones
bool g_reset_ok = false;
constexpr uint32_t kClose = 3;       // what B answers: the menu closes and its parent takes over again
std::atomic<uint64_t> g_opened{0};
const char kEmpty[] = "";

template <class T> bool rd(uint64_t a, T* out) {
    if (!a || !mem::is_mapped(a, sizeof(T))) return false;
    std::memcpy(out, reinterpret_cast<const void*>(a), sizeof(T));
    return true;
}
template <class T> void wr(uint64_t a, T v) { std::memcpy(reinterpret_cast<void*>(a), &v, sizeof(T)); }
uint64_t ptr(const void* p) { return reinterpret_cast<uint64_t>(p); }

// fn(args...) on the guest thread, x8 for a returned object; the registers are put back, x0 is returned.
uint64_t call(::Ctx* c, uint64_t fn, std::initializer_list<uint64_t> args, uint64_t x8 = 0) {
    const ::Ctx saved = *c;
    int i = 0;
    for (uint64_t a : args) c->x[i++] = a;
    c->x[8] = x8;
    dispatch_call(c, fn);
    const uint64_t r = c->x[0];
    *c = saved;
    return r;
}
// the game's own function behind a slot we replaced, as if the slot still pointed at it
void pass(::Ctx* c, uint64_t fn) {
    const uint64_t lr = c->x[30], self = c->fn;
    dispatch_call(c, fn);
    c->x[30] = lr;
    c->fn = self;
}

// ---- the rows ---------------------------------------------------------------------------------------------------------------------------
// A row is a list of values: count(), the current one (get(), -1 when the setting holds something else), set(i) and name(i) (i = -1: what
// the setting holds now). The value box is narrow: names are short, the help line says the rest.
// The game's tab bar (Common_PageTabTxt) has 13 tab slots, 214 wide and 222 apart, centred by its alignment pane A_Tab: four fit the
// Options window (932 wide), a fifth ran past it (Kai, Dec 5). [fefw] options_accessibility_tab (on): Accessibility is a fifth tab and
// the tabs are narrowed so five take the width four did (narrow_tabs). Off: its rows sit at the end of Graphics, four tabs as before.
enum { kPageDisplay, kPageGraphics, kPageFrameRate, kPageAudio, kPageAccess, kPages };
constexpr const char* kTabNames[kPages] = {"Display", "Graphics", "Frame Rate", "Audio", "Accessibility"};
// narrow_tabs failed (the tab bar was not as expected): the next openings use four tabs, the rows in Graphics. Read once per opening
// (g_four_tabs, set in menu_init) so the page count never changes while a menu is open.
bool g_narrow_failed = false;
bool g_four_tabs = false;
bool five_tabs() {
    static const bool on = config_get_bool("fefw", "options_accessibility_tab", true);
    return on && !g_four_tabs;
}
int pages() { return five_tabs() ? kPages : kPages - 1; }

struct Row {
    int page;   // read through page_of()
    const char* label;
    const char* help;
    // a ObeliskChamber.ini key with fixed values
    const char* sec = nullptr;
    const char* key = nullptr;
    const char* def = nullptr;
    const char* const* names = nullptr;
    const char* const* vals = nullptr;
    int n = 0;
    void (*after)() = nullptr;       // applies the new value to the running game
    // or anything else
    int (*count)() = nullptr;
    int (*get)() = nullptr;
    void (*set)(int) = nullptr;
    void (*name)(int, char*, size_t) = nullptr;
    PicturePage preview = PicturePage::None;
};

std::string lower(std::string s) {
    for (char& ch : s) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return s;
}
// Two ini values that mean the same: numbers by value, the yes / no words as 1 / 0, text without case.
std::string norm(const std::string& v) {
    const std::string l = lower(v);
    if (l == "true" || l == "yes" || l == "on") return "1";
    if (l == "false" || l == "no") return "0";
    char* end = nullptr;
    const double d = std::strtod(l.c_str(), &end);
    if (!l.empty() && end && !*end) {
        char buf[32];
        std::snprintf(buf, sizeof buf, "%g", d);
        return buf;
    }
    return l;
}
std::string ini(const char* sec, const char* key, const char* def) { return config_get_str(sec, key, def); }
bool ini_write(const char* sec, const char* key, const std::string& value, bool warn = true) {
    std::string err;
    if (!config_write(sec, key, value, &err)) {
        NXLOG_W(kTag, "cannot write [%s] %s: %s", sec, key, err.c_str());
        if (warn) modnotice::post(modnotice::kHostOwner, modnotice::kLevelWarning, "Could not save the setting. Check that the game can write its ini file.");
        return false;
    }
    NXLOG_I(kTag, "[%s] %s = %s written to %s", sec, key, value.c_str(), config_file_path().c_str());
    return true;
}

play::Settings settings() { return play::ui_host()->settings(); }
template <class F> void edit(F&& f) {
    play::Settings s = settings();
    f(s);
    play::ui_host()->apply(s);       // queued: the main thread applies it at its next frame and writes controls.ini
}
void onoff(int i, char* out, size_t n) { std::snprintf(out, n, "%s", i == 1 ? "On" : "Off"); }
int two() { return 2; }

// Display
constexpr const char* kModeKeys[] = {"windowed", "borderless", "exclusive"};
constexpr const char* kModeNames[] = {"Windowed", "Borderless", "Exclusive"};
constexpr int kSizes[][2] = {{1280, 720}, {1600, 900}, {1920, 1080}, {2560, 1440}, {3840, 2160}};
constexpr extras::UpscaleMode kFilterModes[] = {extras::UpscaleMode::Off, extras::UpscaleMode::Fsr1, extras::UpscaleMode::Nis};
constexpr const char* kFilterNames[] = {"Bilinear", "FSR 1", "NIS"};

int mode_get() {
    const std::string m = settings().display.window_mode;
    for (int i = 0; i < 3; ++i)
        if (m == kModeKeys[i]) return i;
    return -1;
}
int monitor_count() { return 1 + std::max(0, platform::display_count()); }
int monitor_get() {
    const int m = settings().display.monitor;
    return m >= 0 && m < monitor_count() ? m : -1;
}
void monitor_name(int i, char* out, size_t n) {
    char buf[192] = {};
    if (i == 0) std::snprintf(out, n, "Automatic");
    else if (i > 0 && platform::display_name(i, buf, sizeof buf)) std::snprintf(out, n, "%d: %.26s", i, buf);
    else std::snprintf(out, n, "Not connected");
}
int size_get() {
    const play::DisplaySettings d = settings().display;
    for (int i = 0; i < 5; ++i)
        if (kSizes[i][0] == d.width && kSizes[i][1] == d.height) return i;
    return -1;
}
void size_name(int i, char* out, size_t n) {
    const play::DisplaySettings d = settings().display;
    if (i >= 0 && i < 5) std::snprintf(out, n, "%d x %d", kSizes[i][0], kSizes[i][1]);
    else std::snprintf(out, n, "%d x %d", d.width, d.height);
}
int filter_get() {
    const extras::UpscaleMode m = settings().extras.upscale.mode;
    for (int i = 0; i < 3; ++i)
        if (m == kFilterModes[i]) return i;
    return -1;
}

// Camera speed ([fefw] camera_speed_pad / camera_speed_mouse, ObeliskChamber_camera.cpp): 10% to 300% in steps of 5, 100% the game's own.
// A value written by hand between the steps shows as the nearest step until one is chosen.
constexpr int kCamLo = 10, kCamStep = 5, kCamCount = (300 - kCamLo) / kCamStep + 1;
int cam_count() { return kCamCount; }
int cam_index(const char* key) {
    const double v = std::atof(ini("fefw", key, "1").c_str());
    const int pct = v > 0.0 ? static_cast<int>(std::lround(v * 100.0)) : 100;
    return std::clamp((pct - kCamLo + kCamStep / 2) / kCamStep, 0, kCamCount - 1);
}
void cam_write(const char* key, int i) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "%g", (kCamLo + std::clamp(i, 0, kCamCount - 1) * kCamStep) / 100.0);
    if (ini_write("fefw", key, buf)) camera_live();
}
void cam_name(int i, char* out, size_t n) { std::snprintf(out, n, "%d%%", kCamLo + std::clamp(i, 0, kCamCount - 1) * kCamStep); }

// Graphics
constexpr const char* kAnisoNames[] = {"Game default", "2x", "4x", "8x", "16x"};
constexpr int kAnisoValues[] = {0, 2, 4, 8, 16};
int aniso_get() {
    const int a = settings().display.anisotropy;
    for (int i = 0; i < 5; ++i)
        if (kAnisoValues[i] == a) return i;
    return -1;
}
constexpr const char* kWideNames[] = {"Auto", "Off"};
constexpr const char* kWideVals[] = {"auto", "off"};
constexpr const char* kHudNames[] = {"Centre", "Edges", "21:9 Edges"};
constexpr const char* kHudVals[] = {"centre", "edges", "21:9"};
constexpr const char* kRatioNames[] = {"Game default", "33%", "50%", "59%", "67%", "75%", "85%", "98%", "100%", "Handheld"};
constexpr const char* kRatioVals[] = {"0", "0.33", "0.5", "0.59", "0.67", "0.75", "0.85", "0.98", "1.0", "handheld"};
constexpr const char* kReflNames[] = {"Full", "Reduced", "Off"};   // also Motion Blur
constexpr const char* kReflVals[] = {"full", "reduced", "off"};
// Accessibility
constexpr const char* kColourBlindNames[] = {"Off", "Protanopia", "Deuteranopia", "Tritanopia"};
int strength_get() {
    return std::clamp(static_cast<int>(std::lround(settings().extras.picture.colour_blind_strength * 20)), 0, 20);
}
constexpr const char* kShakeNames[] = {"100%", "75%", "50%", "25%", "Off"};
constexpr const char* kShakeVals[] = {"1", "0.75", "0.5", "0.25", "0"};
constexpr const char* kOnOffAoNames[] = {"On", "Off"};
constexpr const char* kOnOffAoVals[] = {"1", "0"};
constexpr const char* kDetailNames[] = {"Full", "Reduced"};
constexpr const char* kDetailVals[] = {"full", "reduced"};
constexpr const char* kNpcNames[] = {"0.5x (fewer)", "0.75x (fewer)", "Console", "1.5x", "2x", "3x", "4x"};   // [fefw] npc_distance (ObeliskChamber_crowd.cpp)
constexpr const char* kNpcVals[] = {"0.5", "0.75", "1", "1.5", "2", "3", "4"};
constexpr const char* kOffOnNames[] = {"Off", "On"};
constexpr const char* kOffOnVals[] = {"0", "1"};
constexpr const char* kMinNames[] = {"50%", "60%", "67%", "70%", "75%", "80%", "85%"};
constexpr const char* kMinVals[] = {"0.5", "0.6", "0.67", "0.7", "0.75", "0.8", "0.85"};
constexpr const char* kGainNames[] = {"Off", "1%", "2%", "3%", "5%"};
constexpr const char* kGainVals[] = {"0", "1", "2", "3", "5"};
constexpr const char* kShadowNames[] = {"Game default", "1024", "1536", "2048", "3072", "4096", "6144", "8192"};
constexpr const char* kShadowVals[] = {"0", "1024", "1536", "2048", "3072", "4096", "6144", "8192"};
constexpr const char* kQualityNames[] = {"Console", "Docked", "Handheld"};
constexpr const char* kQualityVals[] = {"console", "docked", "handheld"};
// What this build can run. Without the vendor upscalers (Linux) DLSS and XeSS cannot, and Auto would only pick one of them; FSR is then FSR 4
// through the fsr4-vk library. Another word that is in the ini already shows as it is and runs as TAAU (extras::upscaler_word_for_build).
#if NXRT_VENDOR_UPSCALERS
constexpr const char* kUpscalerNames[] = {"TAAU", "DLSS", "FSR 3", "XeSS", "Bilinear", "Auto"};
constexpr const char* kUpscalerVals[] = {"taau", "dlss", "fsr3", "xess", "bilinear", "auto"};
#elif NXRT_FFX_UPSCALER
constexpr const char* kUpscalerNames[] = {"TAAU", "FSR 4", "Bilinear"};
constexpr const char* kUpscalerVals[] = {"taau", "fsr3", "bilinear"};
#else
constexpr const char* kUpscalerNames[] = {"TAAU", "Bilinear"};
constexpr const char* kUpscalerVals[] = {"taau", "bilinear"};
#endif
constexpr const char* kPresetNames[] = {"Default", "K", "J", "L", "M", "E", "F"};
constexpr const char* kPresetVals[] = {"default", "k", "j", "l", "m", "e", "f"};
constexpr const char* kRateNames[] = {"Off", "2x1", "2x2", "1x2"};
constexpr const char* kFsrVerNames[] = {"Auto", "FSR 3.1", "FSR 4"};
constexpr const char* kFsrVerVals[] = {"auto", "3.1", "4"};
constexpr const char* kSharpNames[] = {"Off", "0.25", "0.5", "0.75", "1"};
constexpr const char* kSharpVals[] = {"0", "0.25", "0.5", "0.75", "1"};
constexpr const char* kHistoryNames[] = {"6", "8", "12", "16", "24"};
constexpr const char* kHistoryVals[] = {"6", "8", "12", "16", "24"};
constexpr const char* kFgNames[] = {"Off", "DLSS", "FSR 3"};
constexpr const char* kFgVals[] = {"0", "dlss", "fsr3"};

void dynres_after() {
    nxrt::nvn::backend_dynres_set(std::atof(ini("nvn", "dynres_target", "0").c_str()), std::atof(ini("nvn", "dynres_min", "0.7").c_str()),
                                  std::atof(ini("nvn", "dynres_gain", "3").c_str()));
}
// Settings that used to need a restart (ObeliskChamber_res.cpp, ObeliskChamber_play.cpp, the upscaler): the new value is applied to the running game.
void scale_after() { res_live_apply(false); }
void rebuild_after() { res_live_apply(true); }
void dynres_switch_after() {
    if (res_dynres_live(norm(ini("nvn", "dynres", "0")) == "1")) dynres_after();
}
void tuning_after() {
    nxrt::nvn::backend_upscale_tuning(std::atof(ini("dlss", "history_weight", "12").c_str()), std::atof(ini("dlss", "sharpness", "0").c_str()));
}
void smooth_after() {
    const std::string v = norm(ini("fefw", "smooth_step", "auto"));
    play_set_smooth(v == "1" ? 1 : v == "0" ? 0 : -1);
}
void frame_fixes_after() { frame_set_enabled(norm(ini("fefw", "frame_fixes", "1")) != "0"); }
void upscaler_after() { nxrt::nvn::backend_set_upscaler(ini("dlss", "upscaler", "taau").c_str()); }
void preset_after() { nxrt::extras::set_dlss_preset_override(std::max(0, nxrt::extras::dlss_preset_from_word(lower(ini("dlss", "preset", "default"))))); }
void fsr_version_after() { nxrt::extras::temporal_ffx_version_changed(); }
void rate_after() { nxrt::nvn::backend_set_shading_rate(lower(ini("nvn", "shading_rate", "off")).c_str()); }
// Output Size: the shared list (ObeliskChamber_presets.h kOutputChoices), then "Monitor WxH" (the display the window is on) when known.
// Names are short for the narrow value box: the shape first, so the ultrawide sizes read as such.
int output_count() { return kOutputChoiceCount + (monitor_output_value().empty() ? 0 : 1); }
std::string output_val(int i) {
    if (i >= 0 && i < kOutputChoiceCount) return kOutputChoices[i].value;
    return i == kOutputChoiceCount ? monitor_output_value() : std::string();
}
int output_get() {
    std::string v = lower(ini("fefw", "output", "console"));
    if (v == "4k") v = "2160p";
    for (int i = 0; i < output_count(); ++i)
        if (v == output_val(i)) return i;
    return -1;
}
void output_name(int i, char* out, size_t n) {
    if (i >= 0 && i < kOutputChoiceCount) {
        const OutputChoice& o = kOutputChoices[i];
        if (!*o.shape) std::snprintf(out, n, "%s", !std::strcmp(o.value, "window") ? "Window Size" : o.size);
        else {
            int w = 0, h = 0;
            std::sscanf(o.size, "%d x %d", &w, &h);
            std::snprintf(out, n, "%s  %dx%d", o.shape, w, h);
        }
    } else if (i == kOutputChoiceCount && !monitor_output_value().empty()) {
        std::snprintf(out, n, "Monitor %s", monitor_output_value().c_str());
    } else {
        std::snprintf(out, n, "%.24s", ini("fefw", "output", "console").c_str());
    }
}
void output_set(int i) {
    const std::string v = output_val(i);
    if (!v.empty()) ini_write("fefw", "output", v);
}
// Keep the failure visible through the row redraws that follow a render target rebuild.
const char* g_preset_error = nullptr;
int preset_count() { return kGraphicsPresetCount; }
int preset_get() { return graphics_preset_current(); }
void preset_set(int i) {
    const GraphicsPreset& p = kGraphicsPresets[std::clamp(i, 0, kGraphicsPresetCount - 1)];
    for (const char* key : kPresetKeys) {
        if (!std::strcmp(config_source("fefw", key), "env")) {
            g_preset_error = "Not saved (environment)";
            return;
        }
    }
    const int saved = save_graphics_preset(p, [](int k, const char* value) { return ini_write("fefw", kPresetKeys[k], value); });
    if (saved) rebuild_after();
    if (saved < 7) {
        g_preset_error = saved ? "Partly saved" : "Not saved";
        return;
    }
    g_preset_error = nullptr;
    NXLOG_I(kTag, "graphics preset %s: render_ratio %s, shadow_size %s, quality %s, reflections %s, ambient_occlusion %s, crowd_detail %s, scenery_detail %s", p.name,
                p.render_ratio, p.shadow_size, p.quality, p.reflections, p.ambient_occlusion, p.crowd_detail, p.scenery_detail);
}
void preset_name(int i, char* out, size_t n) {
    const char* name = i >= 0 && i < kGraphicsPresetCount ? kGraphicsPresets[i].name : "Custom";
    std::snprintf(out, n, "%s", g_preset_error ? g_preset_error : name);
}
int fg_get() {
    std::string v = lower(ini("dlss", "frame_gen", "0"));
    if (v == "1") v = "dlss";
    if (v == "3") v = "fsr3";
    for (int i = 0; i < 3; ++i)
        if (norm(v) == norm(kFgVals[i])) return i;
    return -1;
}
int three() { return 3; }
int fg_count() { return nxrt::extras::vendor_upscalers_built() ? 3 : 1; }       // without the vendor upscalers only "Off": no DLSS-G, no FSR 3 frame generation
void fg_name(int i, char* out, size_t n) {
    if (i >= 0 && i < fg_count()) std::snprintf(out, n, "%s", kFgNames[i]);
    else std::snprintf(out, n, "%.24s", ini("dlss", "frame_gen", "0").c_str());
}

// Frame rate
constexpr const char* kSmoothNames[] = {"Auto", "On", "Off"};
constexpr const char* kSmoothVals[] = {"auto", "1", "0"};
constexpr const char* kLatencyNames[] = {"Off", "Auto", "On", "Boost"};
bool ini_on(const char* key) { return config_get_bool("fefw", key, false); }
bool rate_locked() {
    for (const char* key : {"fps60", "fps120", "fps240"})
        if (!std::strcmp(config_source("fefw", key), "env")) return true;
    return false;
}
int rate_get() {
    const int fps = saved_gameplay_fps();
    return fps == 240 ? -1 : fps == 120 ? 2 : fps == 60 ? 1 : 0;
}
void apply_saved_rate() { play_set_rate(saved_gameplay_fps()); }
void rate_set(int i) {
    if (rate_locked()) return;
    if (ini_on("fps240")) ini_write("fefw", "fps240", "0");   // the ini's 240 (testing) gives way to a choice made here
    if (i == 2) {
        ini_write("fefw", "fps120", "1");
    } else {
        ini_write("fefw", "fps60", i == 1 ? "1" : "0");
        if (ini_on("fps120")) ini_write("fefw", "fps120", "0");
    }
    apply_saved_rate();
}
void rate_name(int i, char* out, size_t n) {
    const char* value = i < 0 ? "240 fps (testing)" : i == 2 ? "120 fps" : i == 1 ? "60 fps" : "30 fps";
    std::snprintf(out, n, "%s%s", value, rate_locked() ? " (env)" : "");
}
int cap_count() { return static_cast<int>(std::size(kFpsChoices)); }
int cap_get() {
    const int v = settings().display.fps_cap;
    for (int i = 0; i < cap_count(); ++i)
        if (kFpsChoices[i] == v) return i;
    return -1;
}
void cap_name(int i, char* out, size_t n) {
    const int v = i >= 0 && i < cap_count() ? kFpsChoices[i] : settings().display.fps_cap;
    if (v < 0) std::snprintf(out, n, "Refresh rate");
    else if (v == 0) std::snprintf(out, n, "Unlimited");
    else std::snprintf(out, n, "%d fps", v);
}
int four() { return 4; }

// Audio
int volume_count() { return 41; }   // 0 to 200% in steps of 5
int volume_get() { return std::clamp(static_cast<int>(std::lround(settings().audio.volume * 20.0)), 0, 40); }
void volume_set(int i) {
    const double v = std::clamp(i, 0, 40) * 0.05;
    audio::set_master_volume(static_cast<float>(v));
    edit([v](play::Settings& s) { s.audio.volume = v; });
}
void volume_name(int i, char* out, size_t n) { std::snprintf(out, n, "%d%%", (i < 0 ? volume_get() : i) * 5); }
// Output devices: stored by endpoint id (two devices with the same name stay apart, a renamed one is still found); shown by name, with
// " (2)" on a repeated name. The list is read again at most every 2 s, so a device plugged in while the menu is open shows up.
struct MenuDevice {
    std::string id, label;
};
std::vector<MenuDevice>& devices() {
    static std::vector<MenuDevice> list;
    static std::chrono::steady_clock::time_point next{};
    const auto now = std::chrono::steady_clock::now();
    if (now >= next) {
        next = now + std::chrono::seconds(2);
        std::vector<MenuDevice> v;
        std::vector<std::string> names;
        for (const audio::OutputDevice& d : audio::list_output_devices()) {
            if (d.id_utf8.empty()) continue;
            const std::string name = d.name.empty() ? std::string("Output device") : d.name;
            const int same = 1 + static_cast<int>(std::count(names.begin(), names.end(), name));
            names.push_back(name);
            v.push_back({d.id_utf8, same > 1 ? name + " (" + std::to_string(same) + ")" : name});
        }
        list = std::move(v);
    }
    return list;
}
int device_count() { return 1 + static_cast<int>(devices().size()); }
int device_get() {
    const std::string d = settings().audio.device;
    if (d.empty() || d == "default") return 0;
    const auto& list = devices();
    for (size_t i = 0; i < list.size(); ++i)
        if (d == list[i].id) return static_cast<int>(i) + 1;
    for (size_t i = 0; i < list.size(); ++i)   // a name stored by an older version
        if (d == list[i].label) return static_cast<int>(i) + 1;
    return -1;
}
void device_name(int i, char* out, size_t n) {
    const auto& list = devices();
    if (i == 0) std::snprintf(out, n, "System default");
    else if (i > 0 && i < device_count()) std::snprintf(out, n, "%.30s", list[static_cast<size_t>(i - 1)].label.c_str());
    else std::snprintf(out, n, "Not connected");
}

// Audio output options (audio_post.h): they apply live once written.
void post_after() { audio::post_reload(); }
constexpr const char* kSpatialNames[] = {"Off", "On"};
constexpr const char* kSpatialVals[] = {"false", "true"};
constexpr const char* kUpmixNames[] = {"Off", "7.1"};
constexpr const char* kUpmixVals[] = {"off", "7.1"};
constexpr const char* kBalanceNames[] = {"Left 100%", "Left 80%", "Left 60%", "Left 40%", "Left 20%", "Centre",
                                         "Right 20%", "Right 40%", "Right 60%", "Right 80%", "Right 100%"};
constexpr const char* kBalanceVals[] = {"-100", "-80", "-60", "-40", "-20", "0", "20", "40", "60", "80", "100"};
constexpr const char* kLevelNames[] = {"0 dB", "-1 dB", "-2 dB", "-3 dB", "-4 dB", "-5 dB", "-6 dB", "-8 dB", "-10 dB", "-12 dB"};
constexpr const char* kLevelVals[] = {"0", "-1", "-2", "-3", "-4", "-5", "-6", "-8", "-10", "-12"};
constexpr const char* kNightNames[] = {"Off", "Reduced", "Night"};
constexpr const char* kNightVals[] = {"off", "reduced", "night"};
constexpr const char* kCrossNames[] = {"Off", "Light", "Strong"};
constexpr const char* kCrossVals[] = {"off", "light", "strong"};
// The speaker test lists only the speakers the open output has (stereo: two; XAudio2 5.1: the back pair; spatial 5.1: the sides).
int speaker_test_count() { return 1 + static_cast<int>(audio::output_roles().size()); }
int speaker_test_get() {
    const int t = audio::post_settings().test;
    const auto roles = audio::output_roles();
    for (size_t i = 0; i < roles.size(); i++)
        if (static_cast<int>(roles[i]) == t) return static_cast<int>(i) + 1;
    return 0;
}
void speaker_test_set(int i) {
    const auto roles = audio::output_roles();
    audio::set_post_test(i >= 1 && i <= static_cast<int>(roles.size()) ? static_cast<int>(roles[static_cast<size_t>(i - 1)]) : -1);
}
void speaker_test_name(int i, char* out, size_t n) {
    const auto roles = audio::output_roles();
    if (i <= 0 || i > static_cast<int>(roles.size())) std::snprintf(out, n, "Off");
    else std::snprintf(out, n, "%s", audio::speaker_name(roles[static_cast<size_t>(i - 1)]));
}
// The output line, short for the value box: "Spatial 7.1.4", "Spatial 5.1", "Normal 5.1 to 7.1", "Normal stereo"; the full text (device
// and why spatial isn't playing) is on the F1 Audio page and in the log.
void playing_name(int, char* out, size_t n) {
    const std::string st = audio::output_status();
    std::string v;
    if (st.empty()) v = "Nothing yet";
    else if (st.rfind("Windows spatial audio", 0) == 0) v = st.find("7.1.4") != std::string::npos ? "Spatial 7.1.4" : st.find("5.1") != std::string::npos ? "Spatial 5.1" : "Spatial stereo";
    else {
        v = st.find("5.1 to 7.1") != std::string::npos ? "Normal 5.1 to 7.1" : st.find("5.1") != std::string::npos ? "Normal 5.1" : "Normal stereo";
        if (st.find("spatial off") != std::string::npos) v += " (no spatial)";
        if (st.find("kHz)") != std::string::npos) v += " *";
    }
    std::snprintf(out, n, "%.30s", v.c_str());
}

#define INI_ROW(page, label, help, sec, key, def, names, vals, after) \
    Row { page, label, help, sec, key, def, names, vals, static_cast<int>(std::size(vals)), after }
#define FN_ROW(page, label, help, count, get, set, name) \
    Row { page, label, help, nullptr, nullptr, nullptr, nullptr, nullptr, 0, nullptr, count, get, set, name }

Row with_preview(PicturePage page, Row row) {
    row.preview = page;
    return row;
}
template<PicturePage Page>
Row preview_action(const char* label, const char* help) {
    static int selected = 0;
    return with_preview(Page, FN_ROW(kPageDisplay, label, help, [] { return picture_count(Page); }, [] { return selected; },
                                    [](int i) { selected = i; },
                                    [](int i, char* out, size_t n) { std::snprintf(out, n, "%s", picture_label(Page, i)); }));
}

const Row kRows[] = {
    // Display
    FN_ROW(kPageDisplay, "Window Mode", "Borderless keeps the desktop resolution. Exclusive takes over the display.", three, mode_get,
           [](int i) { edit([i](play::Settings& s) { s.display.window_mode = kModeKeys[i]; }); },
           [](int i, char* o, size_t n) { std::snprintf(o, n, "%s", i >= 0 && i < 3 ? kModeNames[i] : "Other"); }),
    FN_ROW(kPageDisplay, "Monitor", "The display the window moves to. The fullscreen modes use it.", monitor_count, monitor_get,
           [](int i) { edit([i](play::Settings& s) { s.display.monitor = i; }); }, monitor_name),
    FN_ROW(kPageDisplay, "Window Size", "The window's size in windowed mode.", [] { return 5; }, size_get,
           [](int i) { edit([i](play::Settings& s) { s.display.width = kSizes[i][0], s.display.height = kSizes[i][1]; }); }, size_name),
    FN_ROW(kPageDisplay, "Keep Aspect Ratio", "On keeps the output's shape, adding black bars where needed. Off stretches the picture to fill the window. Applies at once.", two,
           [] { return settings().display.keep_aspect ? 1 : 0; }, [](int i) { edit([i](play::Settings& s) { s.display.keep_aspect = i == 1; }); }, onoff),
    FN_ROW(kPageDisplay, "Output Size", "What the game draws at, not the window. Screen Resolution follows your display, ultrawide too. Applies on restart.",
           output_count, output_get, output_set, output_name),
    INI_ROW(kPageDisplay, "Ultrawide", "Auto widens the 3D view for a 21:9 or 32:9 Output Size; the UI stays centred. Off stretches. Applies on restart.", "fefw",
            "ultrawide", "auto", kWideNames, kWideVals, nullptr),
    INI_ROW(kPageDisplay, "Ultrawide HUD", "With Ultrawide: Centre keeps the HUD with the menus; Edges moves it to the screen's sides; 21:9 Edges for 32:9 screens. Applies on restart.",
            "fefw", "ultrawide_hud", "centre", kHudNames, kHudVals, nullptr),
    preview_action<PicturePage::Hdr>("HDR Settings", "Choose a setting with left or right. Confirm to resume play and adjust it. The panel shows the active signal and any restart needed."),
    preview_action<PicturePage::Picture>("Picture Filters", "Choose a filter with left or right. Confirm to resume play and adjust it. Changes save as you go."),
    with_preview(PicturePage::Filter, FN_ROW(kPageDisplay, "Filter", "Confirm to adjust over the game. FSR 1 and NIS sharpen only when enlarging Output Size to fit the window.", three, filter_get,
           [](int i) { edit([i](play::Settings& s) { s.extras.upscale.mode = kFilterModes[i]; }); },
           [](int i, char* o, size_t n) { std::snprintf(o, n, "%s", i >= 0 && i < 3 ? kFilterNames[i] : "Other"); })),
    FN_ROW(kPageDisplay, "Camera Speed (Stick)", "How fast the right stick turns the camera, on top of the game's own Camera Speed. 100% is the game's own. Applies at once.",
           cam_count, [] { return cam_index("camera_speed_pad"); }, [](int i) { cam_write("camera_speed_pad", i); }, cam_name),
    FN_ROW(kPageDisplay, "Camera Speed (Mouse)", "How fast the mouse turns the camera, on top of the game's own Camera Speed (Mouse). 100% is the game's own. Applies at once.",
           cam_count, [] { return cam_index("camera_speed_mouse"); }, [](int i) { cam_write("camera_speed_mouse", i); }, cam_name),
    // Graphics
    INI_ROW(kPageGraphics, "3D Renderer", "{renderer} is experimental. Mods that change the game's 3D shaders or drawing may have no effect with it. Restart to switch. Menus and movies stay the same.",
            "gfx", "own_renderer", "0", kRendererNames, kRendererVals, nullptr),
    INI_ROW(kPageGraphics, "Glow", "Wide keeps the console look. Narrow uses the picture's pixels, so glows shrink at higher resolutions. Applies at once.",
            "gfx", "own_glow_width", "console", kGlowNames, kGlowVals, apply_glow),
    FN_ROW(kPageGraphics, "Graphics Preset", "Render Scale, Shadow Resolution and Quality apply now. Reflections, Ambient Occlusion, Crowd Detail and Scenery Detail apply on restart.",
           preset_count, preset_get, preset_set, preset_name),
    INI_ROW(kPageGraphics, "Render Scale", "The 3D render size per side as a share of the output. Handheld: 540p, or half an output above 1080p. Applies at once, with a short pause.", "fefw", "render_ratio", "0",
            kRatioNames, kRatioVals, scale_after),
    INI_ROW(kPageGraphics, "Shadow Resolution", "The shadow map's base size. Larger is sharper and costs GPU time. Applies with two short pauses.", "fefw", "shadow_size", "0",
            kShadowNames, kShadowVals, rebuild_after),
    INI_ROW(kPageGraphics, "Quality", "Docked: the docked shadows and effects always. Handheld: the lighter handheld ones, for frame rate. Applies with two short pauses.", "fefw", "quality", "console",
            kQualityNames, kQualityVals, rebuild_after),
    INI_ROW(kPageGraphics, "Reflections", "Both scene renderers show nearby reflections in water from 1.2.0. Reduced limits each ray to 8 steps. Applies on restart.", "fefw",
            "reflections", "full", kReflNames, kReflVals, nullptr),
    INI_ROW(kPageGraphics, "Ambient Occlusion", "The soft shading in corners. Off saves GPU time everywhere, with flatter lighting. Applies on restart.", "fefw",
            "ambient_occlusion", "1", kOnOffAoNames, kOnOffAoVals, nullptr),
    INI_ROW(kPageGraphics, "Crowd Detail", "Reduced: crowds switch to simpler models twice as soon, for busy towns and battles. Applies on restart.", "fefw",
            "crowd_detail", "full", kDetailNames, kDetailVals, nullptr),
    INI_ROW(kPageGraphics, "Scenery Detail", "Reduced: scenery switches to simpler versions at 60% of the distance. Applies on restart.", "fefw",
            "scenery_detail", "full", kDetailNames, kDetailVals, nullptr),
    INI_ROW(kPageGraphics, "NPC Limit", "Townspeople a town shows. Fewer saves CPU and GPU time; more stops pop-in but costs both. Console is the game's own. Applies on restart.",
            "fefw", "npc_distance", "1", kNpcNames, kNpcVals, nullptr),
    FN_ROW(kPageGraphics, "Texture Filtering", "Anisotropic filtering: sharper floors and walls at a slant. Game Default keeps the game's own. Applies at once.",
           [] { return 5; }, aniso_get, [](int i) { edit([i](play::Settings& s) { s.display.anisotropy = kAnisoValues[i]; }); },
           [](int i, char* o, size_t n) { std::snprintf(o, n, "%s", i >= 0 && i < 5 ? kAnisoNames[i] : "Other"); }),
    INI_ROW(kPageGraphics, "Scene Shading Rate", "", "nvn", "shading_rate", "off",
            kRateNames, kRateVals, rate_after),
    // Upscaling (end of Graphics)
    INI_ROW(kPageGraphics, "Upscaler", "Applies at once. DLSS and XeSS only when the game started with them; otherwise TAAU until the next start.", "dlss",
            "upscaler", "taau", kUpscalerNames, kUpscalerVals, upscaler_after),
    INI_ROW(kPageGraphics, "DLSS Model", "K, J, L and M are the transformer models. E and F are older and lighter. Used with DLSS.", "dlss", "preset", "default",
            kPresetNames, kPresetVals, preset_after),
    INI_ROW(kPageGraphics, "FSR Version", "Used with the FSR 3 upscaler on RX 9000 cards. Auto: FSR 4 when the driver has everything it needs, else 3.1. "
            "Applies at once.", "upscale", "fsr_version", "auto", kFsrVerNames, kFsrVerVals, fsr_version_after),
    INI_ROW(kPageGraphics, "FSR 3 Sharpening", "Used with the FSR 3 upscaler. Applies at once.", "dlss", "sharpness", "0", kSharpNames, kSharpVals, tuning_after),
    INI_ROW(kPageGraphics, "TAAU History", "Used with TAAU. Higher is smoother and slower to follow change. Applies at once.", "dlss", "history_weight", "12",
            kHistoryNames, kHistoryVals, tuning_after),
    FN_ROW(kPageGraphics, "Frame Generation", "One generated frame per rendered frame. Keep vsync and low latency off. Applies on restart.", fg_count, fg_get,
           [](int i) { ini_write("dlss", "frame_gen", kFgVals[i]); }, fg_name),
    // Frame rate
    FN_ROW(kPageFrameRate, "Gameplay Frame Rate", "30 is the game's own. 120 needs a fast PC; vsync or a Refresh rate limit holds it to the display's rate. Applies at once.", three, rate_get, rate_set,
           rate_name),
    INI_ROW(kPageFrameRate, "Smooth Time Step", "Keeps the game clock exact when frames are uneven. Auto is on above 30 fps. Applies at once.", "fefw", "smooth_step", "auto",
            kSmoothNames, kSmoothVals, smooth_after),
    INI_ROW(kPageFrameRate, "Frame-Rate Fixes", "Keeps physics, capes, cutscene shakes, map markers and dialogue typing at their real speed at 60 and 120 fps. Applies at once.",
            "fefw", "frame_fixes", "1", kOffOnNames, kOffOnVals, frame_fixes_after),
    FN_ROW(kPageFrameRate, "Vsync", "Off works with G-Sync and FreeSync and the frame limit. On lets the display pace.", two,
           [] { return settings().display.vsync ? 1 : 0; }, [](int i) { edit([i](play::Settings& s) { s.display.vsync = i == 1; }); }, onoff),
    FN_ROW(kPageFrameRate, "Frame Limit", "Refresh rate follows the display. Gameplay raises lower numeric limits to its own rate. A higher limit does not speed up gameplay.", cap_count, cap_get,
           [](int i) { edit([i](play::Settings& s) { s.display.fps_cap = kFpsChoices[i]; }); }, cap_name),
    FN_ROW(kPageFrameRate, "Low Latency", "NVIDIA Reflex or AMD Anti-Lag 2. Keep it off with frame generation. Applies on restart.", four,
           [] { return std::clamp(static_cast<int>(settings().extras.latency.mode), 0, 3); },
           [](int i) { edit([i](play::Settings& s) { s.extras.latency.mode = static_cast<extras::LatencyMode>(i); }); },
           [](int i, char* o, size_t n) { std::snprintf(o, n, "%s", kLatencyNames[std::clamp(i, 0, 3)]); }),
    INI_ROW(kPageFrameRate, "Dynamic Resolution", "Lowers the 3D render size in 10% steps under the target frame rate. Needs an Output Size.", "nvn", "dynres", "0",
            kOffOnNames, kOffOnVals, dynres_switch_after),
    INI_ROW(kPageFrameRate, "Dynamic Target", "Targets up to the gameplay rate. A lower frame limit also caps the target. Paused keeps full size. A higher saved target returns when the rate rises.", "nvn", "dynres_target", "0",
            kTargetNames, kTargetVals, dynres_after),
    INI_ROW(kPageFrameRate, "Dynamic Lowest Scale", "Dynamic resolution never goes under this share of the render size.", "nvn", "dynres_min", "0.7",
            kMinNames, kMinVals, dynres_after),
    INI_ROW(kPageFrameRate, "Dynamic Least Gain", "What a step down has to add to the frame rate to be kept. Off keeps every step.", "nvn", "dynres_gain", "3",
            kGainNames, kGainVals, dynres_after),
    // Audio
    FN_ROW(kPageAudio, "Master Volume", "Everything the game plays. Above 100% is a boost with a limiter.", volume_count, volume_get, volume_set, volume_name),
    FN_ROW(kPageAudio, "Mute in Background", "Silent while the window is not in focus.", two, [] { return settings().audio.mute_unfocused ? 1 : 0; },
           [](int i) { edit([i](play::Settings& s) { s.audio.mute_unfocused = i == 1; }); }, onoff),
    FN_ROW(kPageAudio, "Mono Audio", "The same sound on every speaker, for players who hear on one side only. Applies at once.", two,
           [] { return settings().audio.mono ? 1 : 0; }, [](int i) { edit([i](play::Settings& s) { s.audio.mono = i == 1; }); }, onoff),
    FN_ROW(kPageAudio, "Output Device", "Where the sound plays. A change opens the new device within a second.", device_count, device_get,
           [](int i) {
               const std::string v = i <= 0 || i >= device_count() ? std::string("default") : devices()[static_cast<size_t>(i - 1)].id;
               edit([v](play::Settings& s) { s.audio.device = v; });
           },
           device_name),
    FN_ROW(kPageAudio, "Speakers", "Stereo, or 5.1 surround for a receiver or surround headset. Applies on restart.", two,
           [] { return settings().audio.channels == 6 ? 1 : 0; }, [](int i) { edit([i](play::Settings& s) { s.audio.channels = i == 1 ? 6 : 2; }); },
           [](int i, char* o, size_t n) { std::snprintf(o, n, "%s", i == 1 ? "5.1 Surround" : "Stereo"); }),
    FN_ROW(kPageAudio, "Playing Through", "What the sound plays through now. Normal is the usual Windows output. (no spatial): Spatial Audio is on but "
           "can't play (see the F1 Audio page for why). *: the device runs at another rate than the game's 48 kHz (often 44.1 kHz); set it to 48 kHz in Windows Sound settings.",
           [] { return 1; }, [] { return 0; }, [](int) {}, playing_name),
    INI_ROW(kPageAudio, "Spatial Audio", "Plays through Windows Sonic, Dolby Atmos or DTS when one is turned on for the device in Windows. For "
            "headphones pick 5.1 Speakers too. Applies on restart.", "audio", "spatial", "false", kSpatialNames, kSpatialVals, nullptr),
    INI_ROW(kPageAudio, "7.1 Upmix", "With 5.1 Speakers on a 7.1 setup: the surrounds play on both the side and back speakers. Applies on restart.",
            "audio", "upmix", "off", kUpmixNames, kUpmixVals, nullptr),
    INI_ROW(kPageAudio, "3D Sound Positions", "Places each 3D sound where it is around the camera instead of the game's own panning. Needs 5.1 "
            "Speakers; height speakers too with Spatial Audio on Atmos. Applies on restart.", "audio", "positional", "false", kSpatialNames, kSpatialVals, nullptr),
    INI_ROW(kPageAudio, "Night Mode", "Turns loud moments like battles and music swells down so they don't jump out when you play quietly. Nothing gets louder. Reduced is gentle; Night is strong. Applies at once.",
            "audio", "night_mode", "off", kNightNames, kNightVals, post_after),
    INI_ROW(kPageAudio, "Headphone Crossfeed", "Blends a little of each side into the other, so stereo on headphones sounds less inside your head. "
            "Stereo only. Applies at once.", "audio", "crossfeed", "off", kCrossNames, kCrossVals, post_after),
    INI_ROW(kPageAudio, "Balance", "Turns one side down. Applies at once.", "audio", "balance", "0", kBalanceNames, kBalanceVals, post_after),
    INI_ROW(kPageAudio, "Centre Level", "The centre speaker against the fronts. Applies at once.", "audio", "level_center", "0", kLevelNames,
            kLevelVals, post_after),
    INI_ROW(kPageAudio, "Surround Level", "The side and back speakers against the fronts. Applies at once.", "audio", "level_surround", "0",
            kLevelNames, kLevelVals, post_after),
    INI_ROW(kPageAudio, "Subwoofer Level", "The subwoofer (LFE) against the fronts. Applies at once.", "audio", "level_lfe", "0", kLevelNames,
            kLevelVals, post_after),
    INI_ROW(kPageAudio, "Height Level", "The four height speakers (Spatial Audio with 3D Sound Positions) against the fronts. Applies at once.",
            "audio", "level_height", "0", kLevelNames, kLevelVals, post_after),
    FN_ROW(kPageAudio, "Speaker Test", "Plays noise on one speaker so you can check it and set the levels above. The game is silent meanwhile; "
           "it stops by itself after 30 seconds.", speaker_test_count, speaker_test_get, speaker_test_set, speaker_test_name),
    // Accessibility (its own tab with [fefw] options_accessibility_tab, else the end of Graphics: page_of)
    with_preview(PicturePage::ColourBlind, FN_ROW(kPageAccess, "Colour Blind Filter", "Moves the colour differences you can't see into ones you can. Confirm to adjust over the game.",
           [] { return 4; }, [] { return std::clamp(settings().extras.picture.colour_blind, 0, 3); },
           [](int i) { edit([i](play::Settings& s) { s.extras.picture.colour_blind = i; }); },
           [](int i, char* o, size_t n) { std::snprintf(o, n, "%s", i >= 0 && i < 4 ? kColourBlindNames[i] : "Other"); })),
    with_preview(PicturePage::Strength, FN_ROW(kPageAccess, "Filter Strength", "How strongly the Colour Blind Filter shifts colours. Confirm to adjust over the game.", [] { return 21; }, strength_get,
           [](int i) { edit([i](play::Settings& s) { s.extras.picture.colour_blind_strength = i * 0.05; }); },
           [](int, char* o, size_t n) { std::snprintf(o, n, "%.0f%%", settings().extras.picture.colour_blind_strength * 100); })),
    INI_ROW(kPageAccess, "Motion Blur", "Camera blur on fast moves. The game's own is already subtle and only in towns. Off can help with motion sickness. Applies on restart.", "fefw",
            "motion_blur", "full", kReflNames, kReflVals, nullptr),
    INI_ROW(kPageAccess, "Camera Shake", "How much the camera shakes in battles, cutscenes and events. Off can help with motion sickness. Applies at once.",
            "fefw", "camera_shake", "1", kShakeNames, kShakeVals, shake_live),
};
constexpr int kRowCount = static_cast<int>(std::size(kRows));
int page_of(const Row& r) { return r.page == kPageAccess && !five_tabs() ? kPageGraphics : r.page; }

int row_count(const Row& r) {
    if (r.vals == kRateVals) return scene_rate_count();
    if (r.vals == kTargetVals) return dynamic_target_count();
    return r.sec ? r.n : r.count();
}
int row_get(const Row& r) {
    if (!r.sec) return r.get();
    if (r.vals == kTargetVals) return dynamic_target_index();
    if (r.vals == kRendererVals) return config_get_bool(r.sec, r.key, false) ? 1 : 0;
    std::string now = r.after == preset_after ? extras::dlss_preset_word(extras::dlss_preset()) : norm(ini(r.sec, r.key, r.def));
    if (extras::kFsr4Word && r.after == upscaler_after && (now == "fsr" || now == "fsr4")) now = "fsr3";   // the same upscaler under its other words
    for (int i = 0; i < row_count(r); ++i)
        if (norm(r.vals[i]) == now) return i;
    return -1;
}
const char* row_blocked(const Row& r) {
    if (!r.sec) return nullptr;
    if (const char* reason = scene_setting_reason(r.key)) return reason;
    if ((r.vals == kRendererVals || r.vals == kGlowVals || r.vals == kRateVals || r.vals == kTargetVals || r.after == preset_after) &&
        !std::strcmp(config_source(r.sec, r.key), "env"))
        return "Set by the environment. Change the override before starting the game.";
    return nullptr;
}
bool preset_field(const Row& r) {
    if (!r.sec || std::strcmp(r.sec, "fefw")) return false;
    for (const char* key : kPresetKeys)
        if (!std::strcmp(r.key, key)) return true;
    return false;
}
bool row_set(const Row& r, int i, bool warn = true) {
    if (row_blocked(r)) return false;
    if (!r.sec) r.set(i);
    else if (!ini_write(r.sec, r.key, r.vals[i], warn)) return false;
    else if (preset_field(r)) g_preset_error = nullptr;
    if (r.after) r.after();
    return true;
}
void row_name(const Row& r, int i, char* out, size_t n) {
    if (!r.sec) r.name(i, out, n);
    else if (r.vals == kRateVals && i < 0 && lower(ini(r.sec, r.key, r.def)) == "scene:1x2")
        std::snprintf(out, n, "Off (no 1x2)");
    else if (r.after == preset_after && i >= 0 && i < r.n && !std::strcmp(config_source(r.sec, r.key), "env"))
        std::snprintf(out, n, "%s (env)", r.names[i]);
    else if (i >= 0 && i < r.n) std::snprintf(out, n, "%s", r.vals == kRendererVals ? gfx::renderer_text(r.names[i]) : r.names[i]);
    else std::snprintf(out, n, "%.24s", ini(r.sec, r.key, r.def).c_str());
}
// One step along the row's values; false at an end without wrap (and for a row with one value).
bool row_step(const Row& r, int dir, bool wrap) {
    const int n = row_count(r), cur = row_get(r);
    if (n < 1) return false;
    int next = cur < 0 ? (dir > 0 ? 0 : n - 1) : cur + dir;
    if (next < 0 || next >= n) {
        if (!wrap) return false;
        next = next < 0 ? n - 1 : 0;
    }
    if (next == cur) return false;
    return row_set(r, next);
}

// ---- the game side -----------------------------------------------------------------------------------------------------------------------
// The fake table entries the items point at: the game only reads the first byte (the tab's page) through our vtables; the rest is shaped as
// its own entries are (type 1 = choice row, empty message ids, an empty list of value names).
struct Entry {
    uint8_t page, type;
    uint8_t pad[6];
    uint64_t label_mid, help_mid;
    uint64_t names[3];
    uint32_t setting;
    uint32_t pad2;
};
static_assert(sizeof(Entry) == 56);
Entry g_entries[kRowCount] = {};
char g_value[kRowCount][64] = {};
Entry g_list_entry[kListPages] = {}; // one per tab: a row's entry only tells its page
char g_list_label[64] = {}, g_list_value[64] = {}, g_list_help[320] = {};

// The pick list's row behind an item, -1 when it is not one.
int list_row(uint64_t item) {
    uint64_t vt = 0;
    uint32_t i = 0;
    if (!rd(item, &vt) || vt != ptr(&g_ivt2[2]) || !rd(item + kItemSetting, &i) || static_cast<int>(i) >= g_list.count) return -1;
    return static_cast<int>(i);
}
bool is_list_menu(uint64_t menu) {
    uint64_t vt = 0;
    return rd(menu, &vt) && vt == ptr(&g_mvt2[2]);
}

const Row* row_of(uint64_t item) {
    uint64_t vt = 0;
    uint32_t i = 0;
    if (!rd(item, &vt) || vt != ptr(&g_ivt[2]) || !rd(item + kItemSetting, &i) || i >= static_cast<uint32_t>(kRowCount)) return nullptr;
    return &kRows[i];
}
// The weak layout part at `at` (pointer, control block) when it is still alive: 0 otherwise.
uint64_t part_alive(uint64_t at) {
    uint64_t p = 0, ctl = 0;
    int64_t owners = -1;
    if (!rd(at, &p) || !rd(at + 8, &ctl) || !p || !ctl || !rd(ctl + 8, &owners) || owners < 0) return 0;
    return p;
}

void item_text(::Ctx* c) {
    const Row* r = row_of(c->x[0]);
    c->x[0] = ptr(r ? r->label : kEmpty);
}
// The game asks slot 58 on focus as well as before a step. The pick list retains the original slot.
void item_ready(::Ctx* c) {
    const Row* r = row_of(c->x[0]);
    if (r && row_blocked(*r)) c->x[0] = 0;
    else pass(c, g_ivt2[2 + kISlotReady]);
}
// slot 70: the value's name into the row's "T_Txt"
void item_value(::Ctx* c) {
    const uint64_t item = c->x[0];
    const Row* r = row_of(item);
    const uint64_t base = part_alive(item + kItemBase);
    if (!r || !base) return;
    char* text = g_value[r - kRows];
    const bool blocked = row_blocked(*r) != nullptr;
    if (blocked && r->vals == kRateVals && scene_setting_reason(r->key))
        std::snprintf(text, sizeof g_value[0], "Unsupported");
    else if (blocked && r->key && scene_setting_reason(r->key))
        std::snprintf(text, sizeof g_value[0], "%s", r->vals == kGlowVals ? "Set by Game" : "Game only");
    else row_name(*r, row_get(*r), text, sizeof g_value[0]);
    call(c, g_base + kSetText, {base, g_base + kStrTxt, ptr(text)});
    if (blocked && g_arrows_ok) call(c, g_base + kArrowsShow, {base, 0});
}
// A held pause menu can replace the scene with a blurred still. Result 4 closes through the
// outermost MenuProcInst on both builds, including the game's normal cleanup and transition.
uint64_t g_acall_orig = 0;
void item_acall(::Ctx* c) {
    const uint64_t item = c->x[0];
    const Row* r = row_of(item);
    if (!r || r->preview == PicturePage::None) return pass(c, g_acall_orig);
    if (!(call(c, g_ivt[2 + kISlotReady], {item}) & 1)) { c->x[0] = 1; return; }
    const int offset = r->preview == PicturePage::Hdr || r->preview == PicturePage::Picture ? row_get(*r) : 0;
    if (!menu_open_picture(r->preview, offset)) {
        modnotice::post(modnotice::kHostOwner, modnotice::kLevelWarning, "Picture adjustments need the settings overlay.");
        c->x[0] = 1;
        return;
    }
    c->x[0] = 4;
}
// A preset changes seven rows. The gameplay rate also changes the visible Dynamic Target.
bool links_rows(const Row* r) { return r && (r->set == preset_set || preset_field(*r) || r->set == rate_set); }
// The rows' update (slot 18, every frame for a row on screen; the game's own, then ours). After a step on Graphics Preset, Render Scale, Shadow
// Resolution or Quality, and after Restore Defaults, every row on screen draws its value again a few times over 1.5 s (long enough for a render-target rebuild that holds frames): those steps rebuild
// the render targets (twice: the second rebuild a few frames later), and on a PC the preset row kept showing its old name though the step
// had happened and been drawn.
// Only rows on screen. The menu's layout has N line parts (L_MenuItem00.., counted into menu+0x248 by 0x170fc40); 0x17126c0 binds the
// page's shown rows to them by (position among the shown rows) mod N, so rows k and k+N hold the same live text part for as long as the
// page is up, and nothing in an item says which of them the part shows. The first row on screen is menu+0x228 (0x1712b00). The game's row
// update (slot 18, 0x1718f40) runs for every row of the page, on screen or not, so a redraw from it, or one over all the menu's rows
// (the old redraw_all and Restore Defaults loops), wrote rows further down into the top rows' boxes: after a scroll and a preset step the
// Graphics page's top rows showed the values of the rows 15 below them (Upscaler's "DLSS" on Graphics Preset, DLSS Model's "E" on Output
// Size; Kai, Dec 3). So a row draws again only when top <= k < top + N (row_on_screen; offsets read from the lifted code, Dec 3).
uint64_t g_update_orig = 0;              // the game's slot 18 (also the pick list's, list_update)
std::chrono::steady_clock::time_point g_rows_until, g_rows_gen_at;
uint32_t g_rows_gen = 0, g_row_seen[kRowCount] = {};
const auto& kMenuItemsVec = g_build.menu.kMenuItems;
const auto& kMenuTop = g_build.menu.kMenuTop;
const auto& kMenuLines = g_build.menu.kMenuLines;
constexpr uint64_t kItemMenu = 0x8, kISlotShownOff = 6 * 8;   // item: its menu; vtable slot 6: shown on the menu's current page
// The page's shown rows and their positions k, worked out once per redraw generation; whether a row is on screen is checked against the
// menu's first row on screen at the moment it would draw (a scroll inside a generation moves it).
// The pick list (list_update) has the same row update and so the same need: it keeps its own positions.
struct RowPos {
    std::unordered_map<uint64_t, uint32_t> pos;   // item -> its line on the page
    uint64_t menu = 0;
    uint32_t lines = 0;
    int told = 0;
    bool warned = false;
};
RowPos g_opt_pos, g_list_pos;
void rows_positions(::Ctx* c, uint64_t menu, RowPos& rp, const char* what, const char* without) {
    rp.pos.clear();
    rp.menu = 0;
    uint64_t b = 0, e = 0;
    uint32_t lines = 0;
    if (!menu || !rd(menu + kMenuItemsVec, &b) || !rd(menu + kMenuItemsVec + 8, &e) || e <= b || (e - b) % 8 || e - b > 8 * 4096 ||
        !mem::is_mapped(b, e - b) || !rd(menu + kMenuLines, &lines) || lines == 0 || lines > 64) {
        if (!rp.warned) {
            rp.warned = true;
            NXLOG_W(kTag, "%s rows: the menu's rows or line count do not read as expected: %s", what, without);
        }
        return;
    }
    uint32_t k = 0;
    for (uint64_t p = b; p < e; p += 8) {
        uint64_t it = 0, vt = 0, shown_fn = 0;
        if (!rd(p, &it) || !it || !rd(it, &vt) || !rd(vt + kISlotShownOff, &shown_fn) || !shown_fn || !fn_lookup(shown_fn)) continue;
        if (!(call(c, shown_fn, {it}) & 1)) continue;
        rp.pos.emplace(it, k++);
    }
    rp.menu = menu, rp.lines = lines;
    uint32_t top = 0;
    if (rp.told < 8 && rd(menu + kMenuTop, &top)) {
        ++rp.told;
        NXLOG_I(kTag, "%s rows: %u shown on the page, first on screen %u, %u lines", what, k, top, lines);
    }
}
// `item` is on screen now: top <= k < top + N.
bool row_on_screen(uint64_t item, const RowPos& rp) {
    uint32_t top = 0;
    if (!rp.menu || !rd(rp.menu + kMenuTop, &top)) return false;
    const auto f = rp.pos.find(item);
    return f != rp.pos.end() && f->second >= top && f->second < top + rp.lines;
}
void rows_redraw_soon() { g_rows_until = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500); }
void item_update(::Ctx* c) {
    const uint64_t item = c->x[0];
    pass(c, g_update_orig);
    static const char* last_note = nullptr;
    if (const char* note = scene_view_note(); note != last_note) {
        last_note = note;
        rows_redraw_soon();
    }
    const Row* r = row_of(item);
    const auto now = std::chrono::steady_clock::now();
    if (!r || now >= g_rows_until) return;
    if (now - g_rows_gen_at > std::chrono::milliseconds(100)) {
        g_rows_gen_at = now;
        ++g_rows_gen;
        uint64_t menu = 0;
        rd(item + kItemMenu, &menu);
        rows_positions(c, menu, g_opt_pos, "options", "rows are not drawn again after a preset step");
    }
    uint32_t& seen = g_row_seen[r - kRows];
    if (seen == g_rows_gen) return;
    seen = g_rows_gen;
    if (!row_on_screen(item, g_opt_pos)) return;   // off screen: its part shows another row
    if (part_alive(item + kItemBase)) call(c, g_ivt[2 + kISlotRedraw], {item});
}

// slots 39 / 40: (item, wrap) -> changed, as the game's: the value, a redraw, the arrow's animation
void item_step(::Ctx* c, int dir) {
    const uint64_t item = c->x[0];
    const bool wrap = c->x[1] & 1;
    const Row* r = row_of(item);
    if (!r || !(call(c, g_ivt[2 + kISlotReady], {item}) & 1) || !row_step(*r, dir, wrap)) {
        c->x[0] = 0;
        return;
    }
    call(c, g_ivt[2 + kISlotRedraw], {item});
    if (links_rows(r)) {
        rows_redraw_soon();   // the other rows on screen, over the next frames: a step that rebuilds the render targets lost the value drawn now
    }
    if (const uint64_t base = part_alive(item + kItemBase)) call(c, g_base + kArrow, {base, dir < 0 ? 1ull : 0ull});
    c->x[0] = 1;
}
void item_next(::Ctx* c) { item_step(c, 1); }
void item_prev(::Ctx* c) { item_step(c, -1); }

// The pick list's rows: a label, a value that only describes, and A picks the row and closes the list.
// ProcConfigMenu::GetLayoutName. Only Save / Load uses the extra layout in CommonMenu.arc.
void list_layout(::Ctx* c) {
    static char reports[] = "Common_Reports";
    if (g_list.report) c->x[0] = ptr(reports);
    else pass(c, g_mvt[2 + 33]);
}
void list_title(::Ctx* c) {
    switch (g_list.file_menu) {
    case OptList::FileMenu::Load: c->x[0] = ptr(msg_ready() ? kLoadMid : "MID_Title_Continue"); break;
    case OptList::FileMenu::Delete: c->x[0] = ptr("MID_Title_SaveDelete"); break;
    case OptList::FileMenu::Save: c->x[0] = ptr("MID_SysMenu_Save"); break;
    }
}
void list_visible(::Ctx* c) { c->x[0] = save_layout::visible; }
// The layout builder reserves one entry per nested part and a stack for the part tree.
void list_parts(::Ctx* c) {
    if (g_list.report) c->x[0] = 160;
    else pass(c, g_mvt[2 + 40]);
}
void list_depth(::Ctx* c) {
    if (g_list.report) c->x[0] = 16;
    else pass(c, g_mvt[2 + 41]);
}
void list_text(::Ctx* c) {
    const int i = list_row(c->x[0]);
    g_list_label[0] = 0;
    if (i >= 0 && g_list.label) g_list.label(i, g_list_label, sizeof g_list_label);
    c->x[0] = ptr(g_list_label);
}
void list_value(::Ctx* c) {
    const uint64_t item = c->x[0];
    const int i = list_row(item);
    if (i < 0) return;
    const uint64_t row = g_list.report || g_list.sort ? part_alive(item + 0x30) : 0;
    // The game's value redraw leaves the label alone. A sort can put a
    // different file under the same native row, so update both together.
    if (row && g_list.sort && g_list.label) {
        g_list.label(i, g_list_label, sizeof g_list_label);
        call(c, g_base + kSetText, {row, g_base + kStrTxt, ptr(g_list_label)});
    }
    if (g_list.report) {
        if (row) g_list.report(c, i, row);
        return;
    }
    const uint64_t base = part_alive(item + kItemBase);
    if (!base) return;
    g_list_value[0] = 0;
    if (g_list.value) g_list.value(i, g_list_value, sizeof g_list_value);
    call(c, g_base + kSetText, {base, g_base + kStrTxt, ptr(g_list_value)});
    // a list whose rows have no left / right (one item per row: the save slots, the mods) shows no arrows on them
    if (!g_list.side && g_arrows_ok) call(c, g_base + kArrowsShow, {base, 0});
}
// Left / right on a row (slots 40 / 39, as the Options rows' "previous / next value"): the owner changes the row's value and says so; the
// value is drawn again and the row's arrow moves, as on an Options row. Without an owner's function: no value, no change.
void list_side(::Ctx* c, int dir) {
    const uint64_t item = c->x[0];
    const int i = list_row(item);
    if (i < 0 || !g_list.side || !(call(c, g_ivt2[2 + kISlotReady], {item}) & 1) || !g_list.side(c, i, dir)) {
        c->x[0] = 0;
        return;
    }
    call(c, g_ivt2[2 + kISlotRedraw], {item});
    if (const uint64_t base = part_alive(item + kItemBase)) call(c, g_base + kArrow, {base, dir < 0 ? 1ull : 0ull});
    c->x[0] = 1;
}
void list_next(::Ctx* c) { list_side(c, 1); }
void list_prev(::Ctx* c) { list_side(c, -1); }
// A prompt the row's pick opened (answer 12) is a process made after the list, under the same parent: while one is there, the list still
// gets the buttons the prompt gets (B on the prompt also closed the list, seen on a PC). Processes: +0x20 = parent, +0x28 = newest child,
// +0x38 = the sibling made before this one. So from a pick that answered 12 the list ignores A and B until the prompt was seen and is gone
// again (or none came within two seconds); the rows' update keeps watch every frame.
// The prompt is the newest process over the list when one is first seen, and "gone" means that process left its parent's children. Waiting
// for nothing at all to be over the list is not enough: the game's Save entry makes a helper process next to its prompt (0x16da940), and
// when the prompt is cancelled that helper can stay, which left the list deaf to A and B until it was opened again (seen on a PC).
// After the prompt's process is gone the guard can still be needed: the game's report window (game::menu::ReportDialog, the window of the
// Save and Continue prompts) can stay up a little longer, and after a save a last step is closed with A. That A also reached the row, which
// asked again 0.86 s after the save (seen on a PC). So while a report window is still registered the guard stays on (kPromptWindow).
// The game keeps one global pointer to "the" report window, [main+0x22a10c0]: a new window is stored there only when it is empty
// (0x16da9f4 and 0x16daf54: adrp x8, the global's page; ldr x9, [x8,#0xc0]; cbnz x9; str ..., [x8,#0xc0]) and its destructor clears it. A prompt made while the old
// window is still there is not registered, so its Yes / No / B close the old one and nothing ever closes the new one: it stayed on screen
// and the field camera no longer turned (seen on a PC). 0x1618dc0(window) closes a window once it has finished opening (what the
// Continue prompt's Yes and No call); it does nothing before that.
// A step the game shows after the prompt's Yes (the save's "saved" step, closed with A) can be a process of its own, made after the prompt:
// with the report window already gone the guard lifted and the A that closed that step reached the row, which asked again 0.65 s after the
// save (seen on a PC with the window check working). So the processes over the list when the prompt is first seen are noted, and once the
// prompt is gone the guard stays on while a process made after that is still over the list (kPromptAfter), for at most kAfterWait. The
// Save entry's helper process is made before its prompt, so a helper left after a cancel is in the note and does not hold the list.
enum { kPromptNone, kPromptWaiting, kPromptSeen, kPromptWindow, kPromptAfter };
constexpr auto kAfterWait = std::chrono::seconds(4);
uint64_t g_prompt_snap[16] = {};   // the processes over the list when the prompt was first seen
int g_prompt_snap_n = 0;
int g_guard_logs = 0;              // the guard's per-pick lines: the first 32 of a run
std::atomic<int> g_prompt{kPromptNone};   // also read by the save code on the game's save thread (optmenu_prompt_up)
int g_prompt_ignored = 0;
const auto& kReportWindow = g_build.optmenu.kReportWindow;
const auto& kReportClose = g_build.optmenu.kReportClose;
const auto& kReportStores = g_build.optmenu.kReportStores;
constexpr auto kWindowWait = std::chrono::seconds(5);      // then the window is closed by hand ...
constexpr auto kWindowGiveUp = std::chrono::seconds(8);    // ... and past this the guard lifts whatever is left
constexpr auto kWindowRefuse = std::chrono::seconds(10);   // A on a row is refused while a window is up, for at most this long
bool g_report_ok = false;          // the global is where it was expected (optmenu_install)
uint64_t g_report_at_open = 0;     // the window there when the list was opened: not one of the list's prompts
uint64_t g_report_seen = 0;        // list_acall: the window A was last refused for, and since when
std::chrono::steady_clock::time_point g_report_seen_at;
// The report window that is up and is not the one there when the list was opened; 0 if none (or if the global could not be checked).
uint64_t report_window() {
    uint64_t w = 0;
    if (!g_report_ok || !rd(g_base + kReportWindow, &w) || w == g_report_at_open) return 0;
    return w;
}
uint64_t g_prompt_proc = 0;      // the prompt's process (kPromptSeen)
uint64_t g_list_menu = 0;        // the pick list's menu (build_ours)
// A menu whose item answered 12 notes it (menu +0x160, the handler 0x17141e0) and reads no directions while that is set (its tick,
// 0x1713fb8). The game clears it in the menu's resume (process slot 9, 0x1715cc0), which runs when a process made under the menu ends.
// The prompts over the list are made under the + menu's root instead, so the list was never resumed: after a prompt the cursor no longer
// moved (seen on a PC). The list is resumed here once its prompt is gone.
const auto& kMenuState = g_build.menu.kMenuState;
const auto& kMenuHandle = g_build.optmenu.kMenuHandle;
// The game's own resume is called (it also puts the picked row back to its plain look: with the state alone cleared the row stayed
// highlighted, seen on a PC); the state is cleared here too in case the resume declined.
constexpr int kMSlotResume = 9;
void list_resume(::Ctx* c, uint64_t menu) {
    uint32_t state = 0;
    if (!rd(menu + kMenuState, &state) || state != 12) return;
    if (fn_lookup(g_mvt2[2 + kMSlotResume])) call(c, g_mvt2[2 + kMSlotResume], {menu});
    if (rd(menu + kMenuState, &state) && state == 12) wr<uint32_t>(menu + kMenuState, 0);
    static bool told = false;
    if (!told) {
        told = true;
        NXLOG_I(kTag, "pick list: the prompt over the list is gone: the list reads the directions again");
    }
}
std::chrono::steady_clock::time_point g_prompt_at;
// The processes over the list: the menu's own newest child, else its parent's children made after it, newest first. Returns how many.
int procs_over(uint64_t menu, uint64_t* out, int cap) {
    uint64_t child = 0, parent = 0, p = 0;
    int n = 0;
    if (rd(menu + 0x28, &child) && child) {
        out[n++] = child;
        return n;
    }
    if (!rd(menu + 0x20, &parent) || !parent || !rd(parent + 0x28, &p)) return 0;
    while (p && p != menu && n < cap) {
        out[n++] = p;
        if (!rd(p + 0x38, &p)) break;
    }
    return n;
}
// The prompt is gone: the list takes its buttons again, unless a report window is still up (kPromptWindow, timed from now).
bool prompt_ended(::Ctx* c, uint64_t menu) {
    if (report_window()) {
        g_prompt = kPromptWindow;
        g_prompt_at = std::chrono::steady_clock::now();
        static bool told = false;
        if (!told) {
            told = true;
            NXLOG_I(kTag, "pick list: the prompt is gone but its report window is still up: the list waits for it");
        }
        return false;
    }
    g_prompt = kPromptNone;
    list_resume(c, menu);
    return true;
}
bool under_prompt(::Ctx* c, uint64_t item) {
    if (g_prompt == kPromptNone) return false;
    uint64_t menu = 0, over[16] = {};
    if (!rd(item + 0x8, &menu) || !menu) return false;
    const int n = procs_over(menu, over, 16);
    if (g_prompt == kPromptWaiting) {
        if (n > 0) {
            g_prompt = kPromptSeen;
            g_prompt_proc = over[0];
            g_prompt_snap_n = n;
            std::copy(over, over + n, g_prompt_snap);
        } else if (std::chrono::steady_clock::now() - g_prompt_at > std::chrono::seconds(2)) {
            prompt_ended(c, menu);
        }
    } else if (g_prompt == kPromptWindow) {
        const uint64_t w = report_window();
        const auto waited = std::chrono::steady_clock::now() - g_prompt_at;
        if (!w) {
            g_prompt = kPromptNone;
            list_resume(c, menu);
        } else if (waited > kWindowGiveUp) {
            g_prompt = kPromptNone;
            list_resume(c, menu);
            NXLOG_W(kTag, "pick list: a report window (0x%llx) stayed up %lld s after its prompt and did not close: the list takes A and B again",
                    static_cast<unsigned long long>(w), static_cast<long long>(kWindowGiveUp.count()));
        } else if (waited > kWindowWait) {
            // Its prompt is answered and gone, so nothing else will close it. The close does nothing until the window has finished
            // opening, and nothing while it is already closing, so it is asked every frame until the window is gone.
            static bool told = false;
            if (!told) {
                told = true;
                NXLOG_I(kTag, "pick list: a report window is still up %lld s after its prompt: closing it",
                        static_cast<long long>(kWindowWait.count()));
            }
            call(c, g_base + kReportClose, {w});
        }
    } else if (g_prompt == kPromptAfter) {
        int left = 0;
        for (int k = 0; k < n; ++k) left += std::find(g_prompt_snap, g_prompt_snap + g_prompt_snap_n, over[k]) == g_prompt_snap + g_prompt_snap_n;
        const auto waited = std::chrono::steady_clock::now() - g_prompt_at;
        // Delete's second prompt waits for the player. Never let that answer also activate the row below it.
        if (!left || (g_list.file_menu != OptList::FileMenu::Delete && waited > kAfterWait)) {
            if (g_guard_logs < 32) {
                ++g_guard_logs;
                NXLOG_I(kTag, "pick list: the step(s) after the prompt %s after %lld ms", left ? "are still up, the guard lifts" : "are gone",
                        static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(waited).count()));
            }
            prompt_ended(c, menu);
        }
    } else if (std::find(over, over + n, g_prompt_proc) == over + n) {
        int fresh = 0;
        for (int k = 0; k < n; ++k) fresh += std::find(g_prompt_snap, g_prompt_snap + g_prompt_snap_n, over[k]) == g_prompt_snap + g_prompt_snap_n;
        if (g_guard_logs < 32) {
            ++g_guard_logs;
            NXLOG_I(kTag, "pick list: the prompt is gone; over the list: %d process(es), %d made after the prompt; report window %s", n, fresh,
                    report_window() ? "up" : "none");
        }
        if (fresh) {
            g_prompt = kPromptAfter;
            g_prompt_at = std::chrono::steady_clock::now();
        } else if (prompt_ended(c, menu) && n > 0) {
            static bool told = false;
            if (!told) {
                told = true;
                NXLOG_I(kTag, "pick list: the prompt is gone and %d other process(es) stay over the list: the list takes A and B again", n);
            }
        }
    }
    if (g_prompt == kPromptNone) g_prompt_ignored = 0, g_prompt_proc = 0, g_prompt_snap_n = 0;
    return g_prompt != kPromptNone;
}
void list_acall(::Ctx* c) {
    const uint64_t item = c->x[0];
    const int i = list_row(item);
    if (i < 0 || !(call(c, g_ivt2[2 + kISlotReady], {item}) & 1)) {
        c->x[0] = 1;
        return;
    }
    if (under_prompt(c, item)) {      // the A that answered a prompt over the list
        c->x[0] = 0;
        return;
    }
    // A report window still up (the guard gave up on it, or it came from elsewhere): a prompt made now would not be registered and would
    // stay on screen, so the row is refused (the game's "no" sound) until it is gone, for at most kWindowRefuse per window.
    if (const uint64_t w = report_window()) {
        const auto now = std::chrono::steady_clock::now();
        if (w != g_report_seen) g_report_seen = w, g_report_seen_at = now;
        if (now - g_report_seen_at < kWindowRefuse) {
            static bool told = false;
            if (!told) {
                told = true;
                NXLOG_I(kTag, "pick list: A on a row while a report window is still up: refused until it is gone");
            }
            c->x[0] = 1;
            return;
        }
    }
    // the answer is the row's: 3 closes the list, 13 keeps it open and redraws the row's value, anything else goes to the menu as it is
    const uint32_t answer = g_list.pick ? g_list.pick(c, i) : kClose;
    if (answer == 12) {
        g_prompt = kPromptWaiting;
        g_prompt_ignored = 0;
        g_prompt_at = std::chrono::steady_clock::now();
    }
    if (answer == 13) call(c, g_ivt2[2 + kISlotRedraw], {item});
    c->x[0] = answer;
}

// B on a row: the list's owner hears of it, then the game's own slot (it answers "close"). Under a prompt it is the prompt's B: the owner
// hears of it too (it forgets what the row armed, unless the game is already acting on it) and the list stays.
void list_bcall(::Ctx* c) {
    const uint64_t item = c->x[0];
    if (list_row(item) >= 0 && g_list.back) g_list.back();
    if (list_row(item) >= 0 && under_prompt(c, item)) {
        static bool told = false;
        if (!told) {
            told = true;
            NXLOG_I(kTag, "pick list: B reached the list under a prompt: ignored, the list stays");
        }
        if (++g_prompt_ignored < 4) {      // a way out should something else stay over the list
            c->x[0] = 0;
            return;
        }
        g_prompt = kPromptNone;
        g_prompt_ignored = 0;
    }
    pass(c, g_ivt[2 + kISlotBCall]);
}
// Only handle new presses on the current row. Consume presses under a prompt
// so holding a button while dismissing it cannot change the next selection.
uint64_t g_list_held = 0;
bool g_list_date = false;  // order currently shown in the native X button hint
bool list_buttons(::Ctx* c, uint64_t item, int i, bool prompt) {
    uint64_t cur = 0;
    if (!g_list_menu || !rd(g_list_menu + kMenuCurrent, &cur) || cur != item) return false;
    const auto down = hid::sampled_buttons();
    const auto pressed = down & ~g_list_held;
    g_list_held = down;
    if (prompt || g_prompt != kPromptNone) return false;
    const bool sorted = g_list.sort && (pressed & hid::btn(hid::kBtnX)) && g_list.sort(i);
    const bool date = g_list.sorted_by_date && g_list.sorted_by_date(i);
    if (g_list.report && date != g_list_date) {
        // Switching to Autosaves can change the order without an X press.
        // Header slot 12 rebuilds the title and button hints on both builds.
        g_list_date = date;
        const auto refresh = g_header_vt[2 + 12];
        if (fn_lookup(refresh)) call(c, refresh, {g_list_menu + kMenuCount - 16});
    }
    if (sorted) return true;
    if (g_list.y && (pressed & hid::btn(hid::kBtnY))) g_list.y(i);
    return false;
}

// The row's update (slot 18): while the owner says its values may have changed, they are drawn again a few times a second.
uint32_t g_list_gen = 0, g_list_seen[kListMax] = {}, g_list_pos_gen = 0;
std::chrono::steady_clock::time_point g_list_gen_at, g_list_pos_at, g_list_opened_at;
void list_update(::Ctx* c) {
    const uint64_t item = c->x[0];
    pass(c, g_update_orig);
    const int i = list_row(item);
    const bool prompt = i >= 0 && under_prompt(c, item);
    if (i >= 0 && (g_list.y || g_list.sort) && list_buttons(c, item, i, prompt)) ++g_list_gen;
    // the owner asks for the list to close (a save changed what its rows are), once nothing is over it any more
    if (i >= 0 && !prompt && g_prompt == kPromptNone && g_list.close && g_list.close()) {
        optmenu_close_list(c);
        return;
    }
    if (i < 0 || i >= kListMax) return;
    static bool told = false;
    if (!told) {
        told = true;
        NXLOG_I(kTag, "pick list rows are updated by the game each frame: their values can follow a save");
    }
    const auto now = std::chrono::steady_clock::now();
    if (g_list.dirty && g_list.dirty() && now - g_list_gen_at > std::chrono::milliseconds(300)) {
        g_list_gen_at = now;
        ++g_list_gen;
    }
    // Each row is drawn again once per generation, and the list's opening starts a new one: the game's first draw of a row can come
    // before its text part is there (list_value then sets nothing, and the row showed the text the game's reused part last held: another
    // slot's details on the New Slot row, seen on a PC). A row whose part is not there yet is tried again on its next update.
    if (g_list_seen[i] == g_list_gen) return;
    if (!part_alive(item + (g_list.report ? 0x30 : kItemBase))) return;
    // The game runs this update for every row of the page, on screen or not, and a row's part shows whichever row is in that line now:
    // a redraw of a row below the screen wrote its slot's details into a row on screen (the options menu's stale values, #304). So a row
    // off screen waits until it is on screen. Without positions (the menu does not read as expected) every row draws, as before.
    if (g_list_pos_gen != g_list_gen || now - g_list_pos_at > std::chrono::milliseconds(100)) {
        g_list_pos_gen = g_list_gen, g_list_pos_at = now;
        uint64_t menu = 0;
        rd(item + kItemMenu, &menu);
        rows_positions(c, menu, g_list_pos, "pick list", "every row is drawn again, on screen or not");
    }
    // No row reading as shown yet (the first frames after the list opens): wait, without marking the row, so that rows k and k + N
    // are not drawn into one line. Still none after a second (slot 6 means something else here): every row draws, as before.
    const bool none_shown = g_list_pos.menu && g_list_pos.pos.empty();
    if (none_shown && now - g_list_opened_at < std::chrono::seconds(1)) return;
    if (g_list_pos.menu && !none_shown && !row_on_screen(item, g_list_pos)) return;
    g_list_seen[i] = g_list_gen;
    call(c, g_ivt2[2 + kISlotRedraw], {item});
}

// The tab bar's label function: (this, int* page) -> std::string in x8 (libc++, short form: every name is under 23 bytes).
void tab_label(::Ctx* c) {
    int32_t page = 0;
    const uint64_t out = c->x[8];
    rd(c->x[1], &page);
    const char* name = c->x[0] == ptr(g_list.fn) ? (page >= 0 && page < kListPages && g_list.titles[page] ? g_list.titles[page] : kEmpty) : page >= 0 && page < pages() ? kTabNames[page] : kEmpty;
    const size_t len = std::min<size_t>(std::strlen(name), 22);
    uint8_t s[24] = {};
    s[0] = static_cast<uint8_t>(len * 2);
    std::memcpy(s + 1, name, len);
    if (mem::is_mapped(out, sizeof s)) std::memcpy(reinterpret_cast<void*>(out), s, sizeof s);
}

// [fefw] help_unblock (default on; issue #187). The X details box (FloatingHelp, [main+0x2231f30]) opens only while the counter at
// +0xfc is 0 (0x18e44c0). The game's menu OnInit (slot 84, 0x16a4620, copied by menu_init) adds 1 and its close (slot 94, 0x16a4790)
// takes it back. A Load from the pick list ends the game with the list still open, and its close never runs (seen on a PC: the
// list took the block 0 -> 1 and neither its close nor its end ran at the load), so the block stayed 1
// and X did nothing until the game was closed. We remember the count each of our menus holds and give it back when a Load from the
// list goes ahead (optmenu_release_help). If the game does close such a menu after that, its own take-back is undone so it is not
// taken twice.
struct HelpHold { uint64_t menu; int32_t n; };
std::vector<HelpHold> g_help_holds;
std::vector<uint64_t> g_help_released;   // menus whose count we gave back ourselves
uint64_t g_menu_close_orig = 0;          // the game's slot 94
const auto& kMSlotClose = g_build.menu.kMSlotClose;
bool help_fix_on() {
    static const bool on = config_get_bool("fefw", "help_unblock", true);
    return on && g_menu_close_orig;
}
void help_hold(uint64_t menu) {
    std::erase(g_help_released, menu);   // a new menu at the address of an old one
    for (auto& h : g_help_holds)
        if (h.menu == menu) { ++h.n; return; }
    g_help_holds.push_back({menu, 1});
}
int32_t help_block() {
    uint64_t fh = 0;
    int32_t count = 0;
    return rd(g_base + kUiCount, &fh) && fh && rd(fh + 0xfc, &count) ? count : -99;
}
// slot 94: the game's close gives the count back itself
void menu_close(::Ctx* c) {
    const uint64_t menu = c->x[0];
    std::erase_if(g_help_holds, [menu](const HelpHold& h) { return h.menu == menu; });
    const bool released = std::erase(g_help_released, menu) > 0;
    const int32_t before = help_block();
    pass(c, g_menu_close_orig);
    const int32_t after = help_block();
    uint64_t fh = 0;
    if (released && after < before && rd(g_base + kUiCount, &fh) && fh) wr<int32_t>(fh + 0xfc, before);
}

// Five tabs in the width of four ([fefw] options_accessibility_tab). The tab bar part's alignment pane A_Tab lines up its visible children
// (L_ArrowL, L_Tab00..12, L_ArrowR) by their widths, 8 apart: each tab part (214), its window Bg (214) and its text box T_Txt (174)
// become kTabPitch / n - 8 (T_Txt 10 narrower than its tab, so "Accessibility" still fits), and A_Tab is marked for layout again. nn::ui2d::Pane: +0x8 its node in the parent's child list (prev, next), +0x20 its own child list's root node, +0x50 the size
// (w, h), +0xb0 the name (as ObeliskChamber_wide.cpp reads them). Every pane is checked by name; anything unexpected leaves the bar as
// the game made it, with a log line.
constexpr float kTabPitch = 888.0f;   // what four tabs take: 4 x 222
constexpr uint64_t kPaneNode = 0x8, kPaneChildren = 0x20, kPaneSizeW = 0x50, kPaneNameAt = 0xb0;
bool pane_named(uint64_t pane, const char* name) {
    char n[25] = {};
    if (!pane || !mem::is_mapped(pane + kPaneNameAt, 24)) return false;
    std::memcpy(n, reinterpret_cast<const void*>(pane + kPaneNameAt), 24);
    return std::strcmp(n, name) == 0;
}
template <class F> int each_child(uint64_t pane, F&& f) {
    const uint64_t root = pane + kPaneChildren;
    uint64_t node = 0;
    if (!rd(root + 8, &node)) return -1;
    int n = 0;
    for (; node && node != root && n < 64; ++n) {
        const uint64_t child = node - kPaneNode;
        if (!mem::is_mapped(child, kPaneNameAt + 24)) return -1;
        f(child);
        if (!rd(node + 8, &node)) return -1;
    }
    return node == root ? n : -1;
}
void narrow_tabs(::Ctx* c, uint64_t menu) {
    static char path[] = "L_PageTab/A_Tab";
    const uint64_t align = call(c, g_base + kFindAlign, {menu + kMenuLayout, ptr(path)});
    if (!align || !pane_named(align, "A_Tab")) {
        NXLOG_W(kTag, "options_accessibility_tab: the tab bar's A_Tab was not found; four tabs from the next opening");
        g_narrow_failed = true;
        return;
    }
    // Every pane is found first; nothing is written unless each tab has its Bg and its T_Txt.
    struct Tab { uint64_t part = 0, bg = 0, txt = 0; };
    std::vector<Tab> tabs;
    bool complete = true;
    const int children = each_child(align, [&](uint64_t pane) {
        if (std::strncmp(reinterpret_cast<const char*>(pane + kPaneNameAt), "L_Tab", 5) != 0) return;
        Tab t{pane};
        each_child(pane, [&](uint64_t p) {
            if (pane_named(p, "Bg")) t.bg = p;
            else if (pane_named(p, "T_Txt")) t.txt = p;
        });
        complete = complete && t.bg && t.txt;
        tabs.push_back(t);
    });
    if (children < 0 || tabs.empty() || !complete) {
        NXLOG_W(kTag, "options_accessibility_tab: the tab bar's panes were not as expected (%d children, %zu tabs%s); four tabs from the next opening",
                children, tabs.size(), complete ? "" : ", a tab without Bg or T_Txt");
        g_narrow_failed = true;
        return;
    }
    const float w = std::floor(kTabPitch / static_cast<float>(pages())) - 8.0f;
    float bg_w = 0, txt_w = 0;
    for (const Tab& t : tabs) {
        float tw = 0, tx = 0;
        rd(t.bg + kPaneSizeW, &tw);
        rd(t.txt + kPaneSizeW, &tx);
        const float pad = std::max(tw - tx, 0.0f);   // the layout's room between the window and its text (214 - 174)
        wr<float>(t.part + kPaneSizeW, w);
        wr<float>(t.bg + kPaneSizeW, w);
        wr<float>(t.txt + kPaneSizeW, std::min(tx, w - std::min(pad, 10.0f)));   // the label may use the tab's width but its 5-unit edges
        bg_w = tw, txt_w = tx;
    }
    call(c, g_base + kAlignUpdate, {align});
    static bool logged = false;
    if (!logged) {
        logged = true;
        NXLOG_I(kTag, "options_accessibility_tab: %zu tabs narrowed from %.0f to %.0f (text box from %.0f); %d children in A_Tab", tabs.size(), bg_w, w,
                txt_w, children);
    }
}

// slot 84, the game's OnInit with our label function (its own reads a table of three message ids)
void menu_init(::Ctx* c) {
    const uint64_t menu = c->x[0];
    if (!is_list_menu(menu)) g_four_tabs = g_narrow_failed;
    uint64_t weak[2] = {0, 0};
    // the label function: an object whose first word is its vtable; the list's lives in g_list, so tab_label can tell the two apart
    uint64_t fn_local[5] = {ptr(&g_fvt[2]), 0, 0, 0, 0};
    uint64_t* fn = fn_local;
    if (is_list_menu(menu)) {
        g_list.fn[0] = ptr(&g_fvt[2]);
        fn = g_list.fn;
    }
    fn[4] = ptr(fn);
    call(c, g_base + kGetPart, {menu + kMenuLayout, g_base + kStrPageTab}, ptr(weak));
    const uint64_t layer = call(c, g_mvt[2 + kMSlotLayer], {menu}) & 0xffffffffull;
    call(c, g_base + kSetupText, {menu + kMenuTab, ptr(weak), ptr(fn), layer, 4, 5});
    if (weak[1]) call(c, g_base + kReleaseWeak, {weak[1]});
    if (five_tabs() && !is_list_menu(menu)) narrow_tabs(c, menu);
    uint64_t info = 0, counter = 0;
    if (rd(g_base + kMapInfo, &info) && info) call(c, g_base + kMapNotify, {info, 15});
    int32_t count = 0;
    if (rd(g_base + kUiCount, &counter) && counter && rd(counter + 0xfc, &count)) {
        wr<int32_t>(counter + 0xfc, std::max(count, -1) + 1);
        if (help_fix_on()) help_hold(menu);
    }
}
// [fefw] help_wrap (default on). The help box at the bottom is one line of about 95 letters wide and the text is centred, so a longer
// help line ran past both of its sides (Kai's screenshot, Dec 3). With this on, a help text is broken at the last space before
// kHelpWrap letters (a letter is a UTF-8 code point, so a button glyph counts once), keeping the line breaks it already has. A word
// longer than a line is left whole. The box holds three lines (the Save list's help is three).
constexpr int kHelpWrap = 80;
bool help_wrap_on() {
    static const bool on = config_get_bool("fefw", "help_wrap", true);
    return on;
}
const char* help_wrap(const char* in) {
    static char out[512];
    if (!help_wrap_on()) return in;
    size_t o = 0, space = sizeof out;   // space: where the line's last space was written, or sizeof out for none
    int col = 0, col_at_space = 0;
    for (const char* p = in; *p && o + 1 < sizeof out; ++p) {
        const char ch = *p;
        if (ch == '\n') {
            out[o++] = ch;
            col = 0;
            space = sizeof out;
            continue;
        }
        if (ch == ' ') {
            space = o;
            col_at_space = col;
        }
        out[o++] = ch;
        if ((static_cast<unsigned char>(ch) & 0xc0) != 0x80) ++col;
        if (col > kHelpWrap && space != sizeof out) {
            out[space] = '\n';
            col -= col_at_space + 1;
            space = sizeof out;
        }
    }
    out[o] = 0;
    return out;
}
const char* row_help(const Row& r) {
    if (r.vals == kRateVals) return scene_rate_help();
    if (r.after == scale_after && !ini("fefw", "render", "").empty())
        return "A fixed render size overrides this setting. Clear the fixed size in F1 > Graphics to use Render Scale.";
    if (r.set == preset_set && !ini("fefw", "render", "").empty())
        return "Fixed render size (F1 > Graphics) overrides Render Scale. If render and output aspect ratios differ by over 2%, Game draws the scene. "
               "Shadows and Quality apply now. Restart for Reflections, Ambient Occlusion, Crowd and Scenery Detail.";
    return r.help;
}

// The game's list recycles one more row than is visible. Preserve its row pitch and scroll
// positions. Only the contents of the parts move while New Save File is at the top.
struct ReportRow {
    uint64_t frame = 0, overlay = 0, label = 0, note = 0, report = 0;
};
ReportRow g_report_rows[save_layout::parts]{};
// Only New Save File is shorter. Every file below it moves up by the same amount.
float report_offset(int index) {
    using namespace save_layout;
    return index ? height - new_file : (height - new_file) / 2.f;
}
bool compact_reports(uint64_t menu, int row) {
    uint32_t top = 0;
    return g_list.file_menu == OptList::FileMenu::Save && row >= 0 && g_list.page(row) == 0 &&
           rd(menu + kMenuTop, &top) && top == 0;
}
// BasicMenuItem::GetCursorPosition returns an XYZ triple in s0..s2. The original
// accounts for the frame height. Add the offset of its centre inside the row.
void list_cursor(::Ctx* c) {
    const auto item = c->x[0];
    pass(c, g_ivt[2 + kISlotCursor]);
    if (g_list.report) {
        const int row = list_row(item);
        if (compact_reports(g_list_menu, row))
            c->v[1].f[0] += report_offset(row);
    }
}
void report_spacing(::Ctx* c, uint64_t menu, int row) {
    if (!g_report_rows[0].frame) {
        const auto align = call(c, g_base + kFindAlign, {menu + kMenuLayout, ptr("MenuItemList")});
        if (!align) return;
        each_child(align, [&](uint64_t pane) {
            for (int i = 0; i < save_layout::parts; ++i) {
                char part[] = "L_MenuItem00";
                part[11] += i;
                if (!pane_named(pane, part)) continue;
                auto& parts = g_report_rows[i];
                each_child(pane, [&](uint64_t p) {
                    if (pane_named(p, "Frm")) parts.frame = p;
                    if (pane_named(p, "Overlay")) parts.overlay = p;
                    if (pane_named(p, "L_Report")) parts.report = p;
                    if (pane_named(p, "T_Txt")) parts.label = p;
                    if (pane_named(p, "T_Note")) parts.note = p;
                });
            }
        });
    }
    const bool compact = compact_reports(menu, row);
    auto place = [](uint64_t p, float y, float height = 0.f, float x = 0.f) {
        uint8_t flags = 0;
        if (!p || !rd(p + 0x58, &flags)) return;
        wr<float>(p + 0x34, y);
        if (x) wr<float>(p + 0x30, x);
        if (height) wr<float>(p + 0x54, height);
        wr<uint8_t>(p + 0x58, flags | 0x10);
    };
    for (int i = 0; i < save_layout::parts; ++i) {
        const auto& parts = g_report_rows[i];
        const bool create = compact && i == 0;
        const float y = compact ? report_offset(i) : 0.f;
        const float h = create ? save_layout::new_file : save_layout::height;
        place(parts.frame, y, h);
        place(parts.overlay, y, h);
        place(parts.label, create ? y : y + save_layout::label_y);
        place(parts.note, create ? y : y + save_layout::note_y, 0.f, create ? save_layout::width - 152.f : save_layout::text_x);
        place(parts.report, y + save_layout::report_y);
    }
}

// slot 88: the current row's help line
void menu_help(::Ctx* c) {
    const uint64_t menu = c->x[0];
    uint64_t cur = 0;
    rd(menu + kMenuCurrent, &cur);
    const Row* r = cur ? row_of(cur) : nullptr;
    const int li = cur ? list_row(cur) : -1;
    if (li >= 0 && g_list.report) {
        report_spacing(c, menu, li);
        return;
    }
    if (!r && li < 0) return;
    const char* text = r && r->help ? row_help(*r) : kEmpty;
    std::string dynres_help;
    if (r) {
        if (const char* reason = row_blocked(*r)) text = reason;
        else if (r->vals == kGlowVals) {
            if (const char* note = scene_view_note()) text = note;
        } else if (r->key && !std::strcmp(r->key, "dynres") && res_rebuild_steps()) {
            dynres_help = text;
            dynres_help += own::running() ? " {renderer} rebuilds at each step, which can pause play." : " Rebuilding at each step can pause play.";
            text = dynres_help.c_str();
        } else if (r->vals == kRendererVals) {
            if (const char* problem = scene_view_note()) {
                std::snprintf(g_list_help, sizeof g_list_help, "%s Restart to apply changes.", problem);
                text = g_list_help;
            }
        }
    }
    if (li >= 0) {
        g_list_help[0] = 0;
        if (g_list.help) g_list.help(li, g_list_help, sizeof g_list_help);
        text = g_list_help;
    }
    if (r && li < 0) text = gfx::renderer_text(text);
    text = help_wrap(text);
    call(c, g_base + kSetText, {menu + kMenuLayout, g_base + kStrInfoTxt, ptr(text)});
    if (const uint64_t align = call(c, g_base + kFindAlign, {menu + kMenuLayout, g_base + kStrInfo})) call(c, g_base + kAlignUpdate, {align});
}
// Which rows the screen shows: the ones that belong to one upscaler only when that one (or Auto) is chosen; FSR Version also only on an
// RDNA 4 GPU (FSR 4 is AMD's, and on older AMD cards it was a fraction of a frame a second: the ini key stays for those). Read when the screen opens.
bool row_shown(const Row& r) {
    const bool fsr_ver = r.sec && !std::strcmp(r.sec, "upscale") && !std::strcmp(r.key, "fsr_version");
    if (!fsr_ver && (!r.sec || std::strcmp(r.sec, "dlss") != 0)) return true;
    std::string u = lower(ini("dlss", "upscaler", "taau"));
    if (u == "fsr" || (extras::kFsr4Word && u == "fsr4")) u = "fsr3";
    if (fsr_ver) return (u == "fsr3" || u == "auto") && nxrt::extras::temporal_ffx_fsr4_gpu();
    if (!nxrt::extras::vendor_upscalers_built() && (!std::strcmp(r.key, "preset") || (!std::strcmp(r.key, "sharpness") && !nxrt::extras::ffx_upscaler_built())))
        return false;   // DLSS / FSR 3 only
    if (u == "auto") return true;
    if (!std::strcmp(r.key, "preset")) return u == "dlss";
    if (!std::strcmp(r.key, "sharpness")) return u == "fsr3";
    if (!std::strcmp(r.key, "history_weight")) return u == "taau";
    return true;
}

void assign_option_pages() {
    g_preset_error = nullptr;
    for (int i = 0; i < kRowCount; ++i) g_entries[i].page = row_shown(kRows[i]) ? static_cast<uint8_t>(page_of(kRows[i])) : 0xff;
}

// Reset the rows offered when the menu opened. Resetting the upscaler can itself change which rows would be shown.
void reset_all() {
    g_preset_error = nullptr;
    int changed = 0, failed = 0;
    const auto record = [&](bool saved) {
        if (saved) ++changed;
        else ++failed;
        return saved;
    };
    const auto quiet_write = [](const char* sec, const char* key, const char* value) { return ini_write(sec, key, value, false); };
    // a handheld PC goes back to the Handheld preset, what the launcher's first Set up gives it (launcher/src-tauri/src/settings.rs)
    const GraphicsPreset* preset = nullptr;
    if (host_is_handheld())
        for (const GraphicsPreset& p : kGraphicsPresets)
            if (!std::strcmp(p.name, "Handheld")) preset = &p;
    for (const Row& r : kRows) {
        if (!r.sec || g_entries[&r - kRows].page == 0xff) continue;
        if (r.after == preset_after && !config_has(r.sec, r.key)) continue;   // leave an inherited model alone
        const OptionReset reset = option_reset(r.sec, r.key);
        const char* def = r.def;
        for (int k = 0; preset && k < 7; ++k)
            if (!std::strcmp(r.sec, "fefw") && !std::strcmp(r.key, kPresetKeys[k])) def = preset_value(*preset, k);
        const std::string want = norm(def);
        for (int i = 0; i < r.n; ++i) {
            if (norm(r.vals[i]) != want) continue;
            // The effective value can hide a different value on disk, even when it matches the default.
            if (row_get(r) != i || !std::strcmp(config_source(r.sec, r.key), "env"))
                record(reset == OptionReset::SaveOnly ? save_option_default(r.sec, r.key, def, quiet_write) : row_set(r, i, false));
            break;
        }
    }
    // These controls are not simple ini rows. Restore overridden keys on disk without changing the live setting.
    const auto restore = [&](const char* sec, const char* key, const char* value, bool already_default) {
        const bool overridden = !std::strcmp(config_source(sec, key), "env");
        if (already_default && !overridden) return false;
        return record(ini_write(sec, key, value, false)) && !overridden;
    };
    restore("fefw", "output", kOutputChoices[0].value, output_get() == 0);
    // A fixed size would otherwise keep overriding the restored Render Scale.
    if (restore("fefw", "render", "", ini("fefw", "render", "").empty())) scale_after();
    restore("dlss", "frame_gen", kFgVals[0], fg_get() == 0);
    bool rate_changed = false;
    for (const char* key : {"fps60", "fps120", "fps240"})
        if (restore("fefw", key, "0", !ini_on(key))) rate_changed = true;
    if (rate_changed && !rate_locked()) apply_saved_rate();
    bool camera_changed = false;
    for (const char* key : {"camera_speed_pad", "camera_speed_mouse"})
        if (restore("fefw", key, "1", norm(ini("fefw", key, "1")) == "1")) camera_changed = true;
    if (camera_changed) camera_live();
    audio::set_post_test(-1);
    const play::Settings d;
    audio::set_master_volume(static_cast<float>(d.audio.volume));
    edit([&d](play::Settings& s) {
        s.display.window_mode = d.display.window_mode;
        s.display.monitor = d.display.monitor;
        s.display.width = d.display.width, s.display.height = d.display.height;
        s.display.keep_aspect = d.display.keep_aspect;
        s.display.anisotropy = d.display.anisotropy;
        s.display.vsync = d.display.vsync;
        s.display.fps_cap = d.display.fps_cap;
        s.extras.upscale.mode = d.extras.upscale.mode;
        s.extras.latency.mode = d.extras.latency.mode;
        s.audio.volume = d.audio.volume;
        s.audio.mute_unfocused = d.audio.mute_unfocused;
        s.audio.device = d.audio.device;
        s.audio.channels = d.audio.channels;
    });
    if (failed) modnotice::post(modnotice::kHostOwner, modnotice::kLevelWarning, "Could not save all defaults. Check that the game can write its ini file.");
    NXLOG_I(kTag, "Recomp Options restore defaults: %d ini settings saved, %d failed", changed, failed);
}

// "Yes" on the reset prompt. The prompt's choice (class vtable 0x20b0530) calls it from its A handler (0x167a880) as (this, &item) with
// the function at item + 0x80, and answers what it returns: the game's own returns 2 (decided: the prompt closes). On a PC the first
// version reset at once, before the prompt was answered, and returned nothing in particular. So this only resets when it is called the
// way that A handler calls it, and not within a moment of the prompt opening; anything else is logged and changes nothing.
const auto& kVtPromptChoice = g_build.optmenu.kVtPromptChoice;
std::chrono::steady_clock::time_point g_reset_asked_at;
void reset_yes(::Ctx* c) {
    const uint64_t self = c->x[0];
    uint64_t item = 0, item_vt = 0, item_fn = 0;
    rd(c->x[1], &item);
    if (item) rd(item, &item_vt), rd(item + 0x80, &item_fn);
    const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - g_reset_asked_at).count();
    const bool from_choice = item_vt == g_base + kVtPromptChoice && item_fn == self;
    if (!from_choice || ms < 300) {
        NXLOG_W(kTag, "reset: \"yes\" was called %lld ms after the prompt opened, %s (x1 0x%llx, item 0x%llx, its vtable 0x%llx, its function 0x%llx, this 0x%llx, lr 0x%llx): nothing reset",
                ms, from_choice ? "by the prompt's Yes" : "not by the prompt's Yes", static_cast<unsigned long long>(c->x[1]), static_cast<unsigned long long>(item),
                static_cast<unsigned long long>(item_vt), static_cast<unsigned long long>(item_fn), static_cast<unsigned long long>(self),
                static_cast<unsigned long long>(c->x[30]));
        c->x[0] = 0;       // nothing happened: the prompt stays
        return;
    }
    NXLOG_I(kTag, "reset: confirmed on the prompt after %lld ms", ms);
    reset_all();
    rows_redraw_soon();      // the rows on screen draw their values again (item_update; not every row: see there)
    c->x[0] = 2;
}
// The two clones of "yes": the game's, which write its vtable into the copy, then ours over it.
void reset_yes_clone_new(::Ctx* c) {
    pass(c, g_yes_new);
    if (c->x[0] && mem::is_mapped(c->x[0], 16)) wr<uint64_t>(c->x[0], ptr(&g_yvt[2]));
}
void reset_yes_clone_at(::Ctx* c) {
    const uint64_t to = c->x[1];
    pass(c, g_yes_at);
    if (to && mem::is_mapped(to, 16)) wr<uint64_t>(to, ptr(&g_yvt[2]));
}

// ---- Quit Game (the System menu's entry, ObeliskChamber_sysmenu.cpp) -----------------------------------------------------------------
// The game's own yes / no dialog, opened the way its Return to Title entry opens one (SystemMenuItem_ExitTitle::ACall): the prompt helper
// with a message id, a "yes" and a "no" function, then the dialog's own call that puts the cursor on No, and 12 for the menu. The message is
// ours (kQuitMid, ObeliskChamber_msg.cpp); "yes" is the reset prompt's "yes" with our invoke and clones, "no" the reset prompt's "no" (it
// does nothing: the dialog closes). The cursor call is found in the game's Return to Title ACall: the first direct call after the prompt
// helper's, before its "mov w0, #12".
const auto& kVtExitTitle = g_build.optmenu.kVtExitTitle;
constexpr int kExitACallSlot = 25;
uint64_t g_qvt[2 + 9] = {};              // "yes" of the quit dialog
uint64_t g_dialog_no_first = 0;          // the dialog's call that moves its cursor to No (0: not found, Yes stays first)
bool g_quit_ok = false;
std::chrono::steady_clock::time_point g_quit_asked_at;
void quit_yes(::Ctx* c) {
    const uint64_t self = c->x[0];
    uint64_t item = 0, item_vt = 0, item_fn = 0;
    rd(c->x[1], &item);
    if (item) rd(item, &item_vt), rd(item + 0x80, &item_fn);
    const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - g_quit_asked_at).count();
    if (item_vt != g_base + kVtPromptChoice || item_fn != self || ms < 300) {   // as reset_yes: only the dialog's own Yes ends the game
        NXLOG_W(kTag, "quit: \"yes\" was called %lld ms after the dialog opened, not by its Yes: the game goes on", ms);
        c->x[0] = 0;
        return;
    }
    NXLOG_I(kTag, "quit: Yes on the game's dialog after %lld ms", ms);
    play::exit_process(0, "pass", "quit from the System menu");   // the same exit as the F1 menu's Quit game
}
void quit_yes_clone_new(::Ctx* c) {
    pass(c, g_yes_new);
    if (c->x[0] && mem::is_mapped(c->x[0], 16)) wr<uint64_t>(c->x[0], ptr(&g_qvt[2]));
}
void quit_yes_clone_at(::Ctx* c) {
    const uint64_t to = c->x[1];
    pass(c, g_yes_at);
    if (to && mem::is_mapped(to, 16)) wr<uint64_t>(to, ptr(&g_qvt[2]));
}
// The Return to Title ACall's cursor call: after its BL to the prompt helper, the next BL, with a "mov w0, #12" a few instructions on.
uint64_t find_no_first() {
    uint64_t fn = 0;
    if (!rd(g_base + kVtExitTitle + kExitACallSlot * 8, &fn) || !fn_lookup(fn) || !mem::is_mapped(fn, 400 * 4)) return 0;
    auto bl_target = [](uint64_t at, uint32_t w) -> uint64_t {
        if ((w & 0xfc000000u) != 0x94000000u) return 0;
        int64_t imm = static_cast<int64_t>(w & 0x03ffffffu);
        if (imm & (int64_t{1} << 25)) imm -= int64_t{1} << 26;
        return static_cast<uint64_t>(static_cast<int64_t>(at) + imm * 4);
    };
    bool after_prompt = false;
    std::string seen;   // the direct calls met, for the log when the call is not found
    for (int i = 0; i < 400; ++i) {
        uint32_t w = 0;
        rd(fn + i * 4, &w);
        if (w == 0xd65f03c0u && !after_prompt) break;   // ret (after the prompt helper's call an inlined destructor's ret comes first)
        if (after_prompt && w == 0x52800180u) break;      // mov w0, #12 with no call before it
        const uint64_t t = bl_target(fn + i * 4, w);
        if (w == 0x52800180u) seen += " mov-w0-12@" + std::to_string(i);
        if (!t) continue;
        if (seen.size() < 1200) {
            char b[40];
            std::snprintf(b, sizeof b, " bl@%d:0x%llx", i, static_cast<unsigned long long>(t - g_base));
            seen += b;
        }
        if (!after_prompt) {
            after_prompt = t == g_base + kPrompt;
            if (after_prompt) {   // the instructions after the prompt helper's call, for the log when the cursor call is not a BL
                seen += " | after it:";
                for (int k = 1; k <= 40; ++k) {
                    uint32_t v = 0;
                    rd(fn + (i + k) * 4, &v);
                    char b[12];
                    std::snprintf(b, sizeof b, " %08x", v);
                    seen += b;
                }
                seen += " |";
            }
            continue;
        }
        for (int k = 1; k <= 8; ++k) {
            uint32_t v = 0;
            rd(fn + (i + k) * 4, &v);
            if (v == 0x52800180u) return fn_lookup(t) ? t : 0;   // mov w0, #12
        }
        break;
    }
    NXLOG_I(kTag, "quit: Return to Title's ACall 0x%llx (the prompt helper 0x%llx): %s", static_cast<unsigned long long>(fn - g_base),
            static_cast<unsigned long long>(kPrompt), seen.empty() ? "no direct calls" : seen.c_str());
    return 0;
}

// slot 114, minus: the game's "reset the options?" prompt, whose Yes resets ours. Nothing on a pick list.
void menu_minus(::Ctx* c) {
    const uint64_t menu = c->x[0];
    if (is_list_menu(menu) || !g_reset_ok) {
        c->x[0] = 0;
        return;
    }
    static uint64_t ask, yes[6], no[6], none[6];      // static: the prompt copies the functions, the message id is a pointer it may keep
    ask = g_base + kStrResetAsk;
    yes[0] = ptr(&g_yvt[2]), yes[1] = menu, yes[4] = ptr(yes);
    no[0] = g_base + kVtResetNo, no[4] = ptr(no);
    none[4] = 0;
    g_reset_asked_at = std::chrono::steady_clock::now();
    NXLOG_I(kTag, "reset: the prompt is asked for");
    call(c, g_base + kPrompt, {menu, ptr(&ask), ptr(yes), ptr(no), ptr(none)});
    c->x[0] = 12;      // a dialog is up, as the game's own slot answers
}
// slot 142: the game's key help; a pick list (and a screen whose reset prompt is not available) loses its "Reset" entry (a vector of
// 40-byte entries, the message id at +8)
void menu_keyhelp(::Ctx* c) {
    const uint64_t vec = c->x[1];
    const bool reports = is_list_menu(c->x[0]) && g_list.report;
    const bool keep_reset = !is_list_menu(c->x[0]) && g_reset_ok;
    bool sort = reports && g_list.sort && msg_ready();
    const char* sort_mid = g_list_date ? kSortDateMid : kSortSlotMid;
    if (sort && g_list.y) {
        // The game appends Reset + Change, growing its own vector as needed.
        // Keep one extra Reset for Sort before it appends Notes + Confirm.
        uint64_t begin = 0, end = 0, first = 0, last = 0, mid = 0;
        if (rd(vec, &begin) && rd(vec + 8, &end) && end >= begin) {
            call(c, g_base + kKeyHelp, {c->x[0], vec});
            if (!rd(vec, &first) || !rd(vec + 8, &last) || last - first != end - begin + 80 ||
                !rd(last - 72, &mid) || mid != g_base + kStrResetMid) return;
            wr<uint64_t>(vec + 8, last - 40);
        }
    }
    pass(c, g_base + kKeyHelp);
    const uint64_t ret = c->x[0];
    uint64_t b = 0, e = 0;
    if (!keep_reset && rd(vec, &b) && rd(vec + 8, &e) && e > b && (e - b) % 40 == 0 && mem::is_mapped(b, e - b)) {
        for (uint64_t p = b; p + 40 <= e;) {
            uint64_t mid = 0;
            std::memcpy(&mid, reinterpret_cast<const void*>(p + 8), 8);
            if (mid == g_base + kStrResetMid && reports && (sort || g_list.y) && msg_ready()) {
                wr<uint64_t>(p + 8, ptr(sort ? sort_mid : kNotesMid));
                wr<uint32_t>(p + 0x14, sort ? 2 : 3);  // X / Y
                sort = false;
                p += 40;
                continue;
            }
            if (mid != g_base + kStrResetMid) {
                static char decide[] = "MID_Menu_Decide";
                if (reports) wr<uint64_t>(p + 8, ptr(decide));
                p += 40;
                continue;
            }
            std::memmove(reinterpret_cast<void*>(p), reinterpret_cast<const void*>(p + 40), e - p - 40);
            e -= 40;
        }
        wr<uint64_t>(vec + 8, e);
    }
    c->x[0] = ret;
}

void list_keyhelp(::Ctx* c) {
    c->x[0] -= kMenuCount - 16;
    menu_keyhelp(c);
}

// The menu the game's create call just made becomes ours: our vtable, four tabs, our rows.
void build_ours(::Ctx* c, uint64_t menu, int screen) {
    uint64_t heap_var = 0, heap = 0;
    if (!rd(g_base + kHeapGot, &heap_var) || !rd(heap_var, &heap) || !heap) return;
    const bool list = screen == kScreenList;
    const int rows = list ? std::clamp(g_list.count, 0, kListMax) : kRowCount;
    if (list) {
        for (auto& row : g_report_rows) row = {};
        g_prompt = kPromptNone, g_list_menu = menu;
        g_report_at_open = 0, g_report_seen = 0;
        if (g_report_ok) rd(g_base + kReportWindow, &g_report_at_open);
    }
    if (list) {
        std::fill(std::begin(g_list_seen), std::end(g_list_seen), g_list_gen - 1);   // each row is drawn again once (list_update)
        g_list_pos.menu = 0, g_list_pos.pos.clear(), g_list_pos_at = {};          // the old list's rows are gone: positions read again
        g_list_opened_at = std::chrono::steady_clock::now();
    } else assign_option_pages();
    wr<uint64_t>(menu, ptr(list ? &g_mvt2[2] : &g_mvt[2]));
    if (list && g_list.report) {
        wr<uint64_t>(menu + 0xb0, ptr(&g_scroll_vt[2]));
        wr<uint64_t>(menu + kMenuCount - 16, ptr(&g_header_vt[2]));
    }
    wr<int32_t>(menu + kMenuTab, list ? std::clamp(g_list.pages, 1, kListPages) - 1 : pages() - 1);   // the last tab's index
    wr<int32_t>(menu + kMenuCount, 0);                     // no entries of the game's table
    if (!list) {
        int32_t zero = 0;                                  // a cursor slot for each tab past the game's three
        for (int t = 3; t < pages(); ++t) {
            call(c, g_base + kVecAppend, {menu + kMenuCursorA, 1, ptr(&zero)});
            call(c, g_base + kVecAppend, {menu + kMenuCursorB, 1, ptr(&zero)});
        }
    }
    for (int i = 0; i < rows; ++i) {
        const uint64_t item = call(c, g_base + kAllocate, {heap, kItemBytes, 16, 0});
        if (!item || !mem::is_mapped(item, kItemBytes)) return;
        std::memset(reinterpret_cast<void*>(item), 0, kItemBytes);
        wr<uint64_t>(item, ptr(list ? &g_ivt2[2] : &g_ivt[2]));
        wr<uint16_t>(item + 0x50, 0x0101);
        wr<uint8_t>(item + 0x52, 1);
        const int page = list && g_list.page ? std::clamp(g_list.page(i), 0, kListPages - 1) : 0;
        wr<uint64_t>(item + kItemEntry, ptr(list ? &g_list_entry[page] : &g_entries[i]));
        wr<uint8_t>(item + kItemDecidable, 1);
        wr<uint32_t>(item + kItemSetting, static_cast<uint32_t>(i));
        call(c, g_base + kAddItem, {menu, item});
    }
    if (list) NXLOG_I(kTag, "pick list \"%s\" is open: %d rows on %d tab(s)", g_list.titles[0] ? g_list.titles[0] : "", rows, std::clamp(g_list.pages, 1, kListPages));
    else if (g_opened.fetch_add(1) == 0) NXLOG_I(kTag, "the native Recomp Options screen is open: %d rows on %d tabs", kRowCount, pages());
}
// slot 128 of the game's Options menu: its rows, or ours
void menu_build(::Ctx* c) {
    if (g_pending == kScreenNone) {
        pass(c, g_base + kBuild);
        return;
    }
    const int screen = g_pending;
    g_pending = kScreenNone;
    build_ours(c, c->x[0], screen);
}

bool same(uint64_t at, const char* text) {
    const size_t n = std::strlen(text) + 1;
    return mem::is_mapped(g_base + at, n) && !std::memcmp(reinterpret_cast<const void*>(g_base + at), text, n);
}
bool slot_is(uint64_t vt, int slot, uint64_t fn) {
    uint64_t v = 0;
    return rd(g_base + vt + static_cast<uint64_t>(slot) * 8, &v) && v == g_base + fn;
}
}  // namespace

namespace {
int mod_open_list(::Ctx* c, uint64_t item, const ::NxModList* list);   // below: the pick list for code mods

// The overlay runs on the renderer. Coalesce edits there, then call the game's slider
// functions at the next main-thread frame. Never hold the lock across game callbacks.
struct BrightnessState {
    std::atomic<bool> poll{false};
    std::mutex mutex;
    UiBrightness shown;
    bool pending = false;
    uint64_t record = 0;   // identity only, never dereferenced
    int observed = -1;
} g_brightness;

uint64_t brightness_record(::Ctx* c, uint64_t base) {
    const auto& a = g_build.optmenu;
    if (!c || !base || !extras::hdr_game_pq() || !extras::hdr_mode_native()) return 0;
    for (uint64_t fn : {a.kOptionKey, a.kFindOption, a.kGetUiBrightness, a.kSetUiBrightness})
        if (!fn || !fn_lookup(base + fn)) return 0;
    // Getter(0) also returns zero before the option is loaded. Check for the actual
    // UI record (0x1d), distinct from scene brightness (0x1c), before accepting zero.
    uint64_t state, options;
    if (!rd(base + g_build.saveslot.kGameState, &state) || !state || !rd(state + 0x30, &options) ||
        !options || !mem::is_mapped(options, 0x28)) return 0;
    const uint64_t key = call(c, base + a.kOptionKey, {0x1d});
    return key && mem::is_mapped(key, 16) ? call(c, base + a.kFindOption, {options, key}) : 0;
}

void brightness_frame(::Ctx* c, uint64_t base) {
    auto& b = g_brightness;
    const uint64_t record = brightness_record(c, base);
    const auto read_level = [&] {
        const uint32_t level = static_cast<uint32_t>(call(c, base + g_build.optmenu.kGetUiBrightness, {0}));
        return level <= 10 ? static_cast<int>(level) : -1;
    };
    const int level = record ? read_level() : -1;
    UiBrightness edit;
    {
        std::lock_guard lock(b.mutex);
        // A load, a change in the original menu or leaving Native takes priority over a stale edit.
        if (record != b.record || level != b.observed || !b.pending) {
            if (record != b.record || level != b.shown.level) ++b.shown.revision;
            b.record = record;
            b.shown.level = b.observed = level;
            b.pending = false;
            return;
        }
        edit = b.shown;
    }
    // The game's setter scales by ten, notifies option listeners and refreshes the display levels.
    if (level != edit.level) call(c, base + g_build.optmenu.kSetUiBrightness, {static_cast<uint64_t>(edit.level)});
    const int applied = read_level();
    std::lock_guard lock(b.mutex);
    b.observed = applied;
    if (b.shown.revision == edit.revision) {
        if (b.shown.level != applied) ++b.shown.revision;
        b.shown.level = applied;
        b.pending = false;
    }
}
}

UiBrightness native_ui_brightness() {
    auto& b = g_brightness;
    std::lock_guard lock(b.mutex);
    b.poll.store(true);
    return b.shown;
}

void set_native_ui_brightness(UiBrightness from, int level) {
    auto& b = g_brightness;
    std::lock_guard lock(b.mutex);
    if (from.revision != b.shown.revision || b.shown.level < 0 || level < 0 || level > 10 || level == b.shown.level) return;
    b.shown = {level, b.shown.revision + 1};
    b.pending = true;
    b.poll.store(true);
}

void brightness_frame_for_tests(::Ctx* c, uint64_t base) { brightness_frame(c, base); }

void optmenu_install(uint64_t base) {
    g_base = base;
    brightness_frame(nullptr, 0);
    g_on = config_get_bool("fefw", "native_options", true);
}

// Exercise the same rows as the game, without a menu layout or a controller.
std::string option_for_tests(const char* label, int step, const char** help) {
    for (const Row& r : kRows) {
        if (std::strcmp(label, r.label)) continue;
        if (help) *help = row_help(r);
        if (step) row_step(r, step, true);
        char value[64];
        row_name(r, row_get(r), value, sizeof value);
        return value;
    }
    return {};
}
void reset_options_for_tests() {
    assign_option_pages();
    reset_all();
}

// Main thread, once per frame: checks this is the build the addresses are for, then makes the vtables and hooks the builder.
void optmenu_frame() {
    // F1 also works when the Recomp Options entry is disabled. Retire the snapshot
    // after the panel closes, allowing for game frames queued ahead of the renderer.
    static int idle = 0;
    if (g_brightness.poll.exchange(false)) {
        idle = 3;
        brightness_frame(kernel::current_ctx(), g_base);
    } else if (idle && !--idle) {
        brightness_frame(nullptr, 0);
    }
    if (g_ready || g_failed || !g_on || !g_base) return;
    uint64_t probe = 0;
    if (!rd(g_base + kVtMenu + kMSlotBuild * 8, &probe) || !probe) return;      // the game's data is not there yet
    const bool vtables = slot_is(kVtMenu, kMSlotBuild, kBuild) && slot_is(kVtMenu, kMSlotOnInit, kOnInit) && slot_is(kVtMenu, kMSlotHelp, kHelp) &&
                         slot_is(kVtMenu, kMSlotMinus, kMinus) && slot_is(kVtMenu, kMSlotKeyHelp, kKeyHelp) && slot_is(kVtList, kISlotNext, kItemNext) &&
                         slot_is(kVtList, kISlotPrev, kItemPrev) && slot_is(kVtList, kISlotValue, kItemValue) && slot_is(kVtTabFn, kFSlotInvoke, kTabInvoke);
    const bool strings = same(kStrTxt, "T_Txt") && same(kStrInfoTxt, "L_InfoTxt/T_Txt") && same(kStrInfo, "A_Info") && same(kStrPageTab, "L_PageTab") &&
                         same(kStrResetMid, "MID_KeyHelp_Config_Reset");
    bool functions = true;
    for (uint64_t f : {kCreate, kBuild, kKeyHelp, kAllocate, kAddItem, kVecAppend, kGetPart, kSetupText, kReleaseWeak, kSetText, kFindAlign, kAlignUpdate,
                       kArrow, kMapNotify})
        functions = functions && fn_lookup(g_base + f);
    if (!vtables || !strings || !functions || !mem::is_mapped(g_base + kVtMenu - 16, (2 + kMenuSlots) * 8 + sizeof g_scroll_vt + sizeof g_header_vt) ||
        !mem::is_mapped(g_base + kVtList - 16, sizeof g_ivt) ||
        !mem::is_mapped(g_base + kVtTabFn - 16, sizeof g_fvt)) {
        g_failed = true;
        NXLOG_W(kTag, "this build's Options screen is not the one this was written for (vtables %d, strings %d, functions %d): Recomp Options opens the F1 menu",
                vtables, strings, functions);
        return;
    }
    g_arrows_ok = fn_lookup(g_base + kArrowsShow) != nullptr;
    if (!g_arrows_ok) NXLOG_W(kTag, "the value box's arrow switch is not where expected: pick lists keep their arrows");
    std::memcpy(g_mvt, reinterpret_cast<const void*>(g_base + kVtMenu - 16), (2 + kMenuSlots) * 8);
    std::memcpy(g_ivt, reinterpret_cast<const void*>(g_base + kVtList - 16), sizeof g_ivt);
    std::memcpy(g_fvt, reinterpret_cast<const void*>(g_base + kVtTabFn - 16), sizeof g_fvt);
    for (int i = 0; i < kMenuSlots; ++i)
        if (!fn_lookup(g_mvt[2 + i])) g_failed = true;
    for (int i = 0; i < kItemSlots; ++i)
        if (!fn_lookup(g_ivt[2 + i])) g_failed = true;
    if (g_failed) {
        NXLOG_W(kTag, "a slot of the Options screen's vtables is not a function: Recomp Options opens the F1 menu");
        return;
    }
    if (!fn_lookup(g_base + kBaseNext) || !fn_lookup(g_base + kBasePrev)) {
        g_failed = true;
        NXLOG_W(kTag, "the menu item base class is not where it was expected: Recomp Options opens the F1 menu");
        return;
    }
    std::memcpy(g_mvt2, g_mvt, sizeof g_mvt2);
    std::memcpy(g_ivt2, g_ivt, sizeof g_ivt2);
    for (int i = 0; i < kListPages; ++i) {
        g_list_entry[i].page = static_cast<uint8_t>(i);
        g_list_entry[i].type = 1;
        g_list_entry[i].label_mid = g_list_entry[i].help_mid = ptr(kEmpty);
    }
    for (int i = 0; i < kRowCount; ++i) {
        g_entries[i].page = static_cast<uint8_t>(page_of(kRows[i]));
        g_entries[i].type = 1;
        g_entries[i].label_mid = g_entries[i].help_mid = ptr(kEmpty);
    }
    g_mvt[2 + kMSlotOnInit] = hle_register("fefw.optmenu.init", menu_init);
    g_menu_close_orig = g_mvt[2 + kMSlotClose];
    if (fn_lookup(g_menu_close_orig)) g_mvt[2 + kMSlotClose] = hle_register("fefw.optmenu.close", menu_close);
    else g_menu_close_orig = 0;
    g_mvt[2 + kMSlotHelp] = hle_register("fefw.optmenu.help", menu_help);
    g_mvt[2 + kMSlotMinus] = hle_register("fefw.optmenu.minus", menu_minus);
    g_mvt[2 + kMSlotKeyHelp] = hle_register("fefw.optmenu.keyhelp", menu_keyhelp);
    g_ivt[2 + kISlotText] = hle_register("fefw.optmenu.item_text", item_text);
    g_acall_orig = g_ivt[2 + kISlotACall];
    g_ivt[2 + kISlotACall] = hle_register("fefw.optmenu.item_acall", item_acall);
    g_ivt[2 + kISlotNext] = hle_register("fefw.optmenu.item_next", item_next);
    g_ivt[2 + kISlotPrev] = hle_register("fefw.optmenu.item_prev", item_prev);
    g_ivt[2 + kISlotReady] = hle_register("fefw.optmenu.item_ready", item_ready);
    g_ivt[2 + kISlotValue] = hle_register("fefw.optmenu.item_value", item_value);
    g_update_orig = g_ivt[2 + kISlotUpdate];
    g_ivt[2 + kISlotUpdate] = hle_register("fefw.optmenu.item_update", item_update);
    g_fvt[2 + kFSlotInvoke] = hle_register("fefw.optmenu.tab_label", tab_label);
    for (int slot : {kMSlotOnInit, kMSlotHelp, kMSlotMinus, kMSlotKeyHelp, kMSlotClose}) g_mvt2[2 + slot] = g_mvt[2 + slot];
    // ProcConfigMenu has separate interfaces for scrolling and for the screen header and button hints.
    const uint64_t scroll = g_base + kVtMenu + kMenuSlots * 8;
    const uint64_t header = scroll + sizeof g_scroll_vt;
    std::memcpy(g_scroll_vt, reinterpret_cast<const void*>(scroll), sizeof g_scroll_vt);
    std::memcpy(g_header_vt, reinterpret_cast<const void*>(header), sizeof g_header_vt);
    g_scroll_vt[2 + 1] = hle_register("fefw.optmenu.list_visible", list_visible);
    g_header_vt[2 + 3] = hle_register("fefw.optmenu.list_title", list_title);
    g_header_vt[2 + 10] = hle_register("fefw.optmenu.list_keyhelp", list_keyhelp);
    g_mvt2[2 + 33] = hle_register("fefw.optmenu.list_layout", list_layout);
    g_mvt2[2 + 40] = hle_register("fefw.optmenu.list_parts", list_parts);
    g_mvt2[2 + 41] = hle_register("fefw.optmenu.list_depth", list_depth);
    g_ivt2[2 + kISlotCursor] = hle_register("fefw.optmenu.list_cursor", list_cursor);
    g_ivt2[2 + kISlotText] = hle_register("fefw.optmenu.list_text", list_text);
    g_ivt2[2 + kISlotACall] = hle_register("fefw.optmenu.list_acall", list_acall);
    g_ivt2[2 + kISlotValue] = hle_register("fefw.optmenu.list_value", list_value);
    g_ivt2[2 + kISlotBCall] = hle_register("fefw.optmenu.list_bcall", list_bcall);
    g_ivt2[2 + kISlotUpdate] = hle_register("fefw.optmenu.list_update", list_update);
    // the reset prompt: optional (without it minus does nothing and the key help has no Reset entry)
    g_reset_ok = fn_lookup(g_base + kPrompt) && same(kStrResetAsk, "MID_Config_Reset_Confirm") && slot_is(kVtMenu, kMSlotMinus, kMinus) &&
                 mem::is_mapped(g_base + kVtResetYes - 16, sizeof g_yvt) && mem::is_mapped(g_base + kVtResetNo, 9 * 8);
    if (g_reset_ok) {
        std::memcpy(g_yvt, reinterpret_cast<const void*>(g_base + kVtResetYes - 16), sizeof g_yvt);
        uint64_t no_invoke = 0;
        for (int i = 0; i < 9; ++i) g_reset_ok = g_reset_ok && fn_lookup(g_yvt[2 + i]);
        g_reset_ok = g_reset_ok && rd(g_base + kVtResetNo + kFSlotInvoke * 8, &no_invoke) && fn_lookup(no_invoke);
    }
    if (g_reset_ok) {
        g_yes_new = g_yvt[2 + kFSlotCloneNew];
        g_yes_at = g_yvt[2 + kFSlotCloneAt];
        g_yvt[2 + kFSlotInvoke] = hle_register("fefw.optmenu.reset_yes", reset_yes);
        g_yvt[2 + kFSlotCloneNew] = hle_register("fefw.optmenu.reset_yes_clone_new", reset_yes_clone_new);
        g_yvt[2 + kFSlotCloneAt] = hle_register("fefw.optmenu.reset_yes_clone_at", reset_yes_clone_at);
        // Quit Game's dialog: the same "yes" with our own invoke
        std::memcpy(g_qvt, g_yvt, sizeof g_qvt);
        g_qvt[2 + kFSlotInvoke] = hle_register("fefw.optmenu.quit_yes", quit_yes);
        g_qvt[2 + kFSlotCloneNew] = hle_register("fefw.optmenu.quit_yes_clone_new", quit_yes_clone_new);
        g_qvt[2 + kFSlotCloneAt] = hle_register("fefw.optmenu.quit_yes_clone_at", quit_yes_clone_at);
        g_dialog_no_first = find_no_first();
        g_quit_ok = true;
        if (!g_dialog_no_first) NXLOG_W(kTag, "quit: the dialog's cursor call was not found in Return to Title: the Quit Game dialog starts on Yes");
    } else NXLOG_W(kTag, "the Options screen's reset prompt is not where it was expected: minus does nothing on Recomp Options");
    // The report window's global: checked through the two places that store it (see kPromptWindow); without it the list guard works as
    // before (no wait for the window, no refusal, no close).
    g_report_ok = fn_lookup(g_base + kReportClose) && mem::is_mapped(g_base + kReportWindow, 8);
    // Each site starts with the adrp of the global's page (the check read the ldr there before, one instruction early, so it always failed
    // and the list never waited for the window: the save prompt came back after a save, seen on a PC).
    // the ldr and str reach the global through its offset in the page (0xc0 in 131072, 0xe50 in 1.2.0): imm12 = offset / 8
    const uint32_t lo12 = static_cast<uint32_t>((kReportWindow & 0xfffull) / 8) << 10;
    for (uint64_t at : kReportStores) {
        uint32_t w[8] = {};
        bool store = false;
        if (!rd(g_base + at, &w)) g_report_ok = false;
        const bool adrp = (w[0] & 0x9f00001fu) == 0x90000008u;      // adrp x8, page
        int64_t imm = static_cast<int64_t>((((w[0] >> 5) & 0x7ffffu) << 2) | ((w[0] >> 29) & 3u));
        if (imm & (int64_t{1} << 20)) imm -= int64_t{1} << 21;
        const bool page = adrp && static_cast<uint64_t>(static_cast<int64_t>(at & ~0xfffull) + imm * 0x1000) == (kReportWindow & ~0xfffull);
        for (int i = 3; i < 8; ++i) store = store || (w[i] & 0xffffffe0u) == (0xf9000100u | lo12);   // str xN, [x8, #page offset]
        g_report_ok = g_report_ok && page && w[1] == (0xf9400109u | lo12) && (w[2] & 0xff00001fu) == 0xb5000009u && store;   // ldr x9, [x8, #page offset]; cbnz x9
    }
    if (!g_report_ok) NXLOG_W(kTag, "the game's report window is not where it was expected: the save list does not wait for it");
    g_ivt2[2 + kISlotNext] = hle_register("fefw.optmenu.list_next", list_next);
    g_ivt2[2 + kISlotPrev] = hle_register("fefw.optmenu.list_prev", list_prev);
    services::modapi::set_list_opener(mod_open_list);
    const uint64_t slot = g_base + kVtMenu + kMSlotBuild * 8;
    mem::protect(slot & ~0xfffull, 0x1000, mem::Prot::RW);
    wr<uint64_t>(slot, hle_register("fefw.optmenu.build", menu_build));
    g_ready = true;
    NXLOG_I(kTag, "Options screen hooked: Recomp Options opens a native screen ([fefw] native_options)");
}

bool optmenu_ask_quit(::Ctx* c, uint64_t item) {
    if (!g_ready || !g_quit_ok || !msg_ready()) return false;
    uint64_t menu = 0;
    if (!rd(item + 8, &menu) || !menu) return false;
    static uint64_t ask, yes[6], no[6], none[6];      // static: the dialog copies the functions, the message id is a pointer it may keep
    ask = ptr(kQuitMid);
    std::memset(yes, 0, sizeof yes), std::memset(no, 0, sizeof no), std::memset(none, 0, sizeof none);
    yes[0] = ptr(&g_qvt[2]), yes[1] = menu, yes[4] = ptr(yes);
    no[0] = g_base + kVtResetNo, no[4] = ptr(no);
    g_quit_asked_at = std::chrono::steady_clock::now();
    const uint64_t dialog = call(c, g_base + kPrompt, {menu, ptr(&ask), ptr(yes), ptr(no), ptr(none)});
    if (!dialog) {
        NXLOG_W(kTag, "quit: the game made no dialog: the overlay's prompt is used");
        return false;
    }
    if (g_dialog_no_first) call(c, g_dialog_no_first, {dialog});
    static bool told = false;
    if (!told) {
        told = true;
        NXLOG_I(kTag, "quit: the game's own dialog is shown (cursor on %s)", g_dialog_no_first ? "No" : "Yes");
    }
    return true;
}

// From the Recomp Options entry's ACall (item = the entry): opens the screen as the game's own Options entry does. False: not available.
bool optmenu_open(::Ctx* c, uint64_t item) {
    menu_remember_start(*play::ui_host());
    if (!g_ready) return false;
    uint64_t menu = 0, root = 0;
    if (!rd(item + 0x8, &menu) || !menu) return false;
    if (rd(menu + 0x98, &root) && root) menu = root;
    g_pending = kScreenOptions;
    call(c, g_base + kCreate, {menu, 0, 0});
    const bool built = g_pending == kScreenNone;
    g_pending = kScreenNone;
    return built;
}

// A pick list of up to three tabs on the same screen class, opened from a menu item's ACall (item = that item). A on a row calls
// list.pick(c, row), whose answer says what happens next. False: not available.
bool optmenu_list_ready() { return g_ready; }
bool optmenu_open_list(::Ctx* c, uint64_t item, const OptList& list) {
    if (!g_ready || list.count < 1) return false;
    uint64_t menu = 0, root = 0;
    if (!rd(item + 0x8, &menu) || !menu) return false;
    if (rd(menu + 0x98, &root) && root) menu = root;
    g_list = list;
    g_list_date = list.sorted_by_date && list.sorted_by_date(0);
    g_list_held = ~uint64_t{0};
    g_pending = kScreenList;
    call(c, g_base + kCreate, {menu, 0, 0});
    const bool built = g_pending == kScreenNone;
    g_pending = kScreenNone;
    return built;
}
// The same list for a code mod (nxrt/mod_api.h version 4, open_list): the mod's list is kept and its functions are reached through ours.
namespace {
::NxModList g_mod_list{};
int mod_page(int row) { return g_mod_list.page ? g_mod_list.page(row, g_mod_list.user) : 0; }
void mod_label(int row, char* out, size_t n) { if (g_mod_list.label) g_mod_list.label(row, out, n, g_mod_list.user); }
void mod_value(int row, char* out, size_t n) { if (g_mod_list.value) g_mod_list.value(row, out, n, g_mod_list.user); }
void mod_help(int row, char* out, size_t n) { if (g_mod_list.help) g_mod_list.help(row, out, n, g_mod_list.user); }
uint32_t mod_pick(::Ctx* c, int row) { return g_mod_list.pick ? g_mod_list.pick(c, row, g_mod_list.user) : kClose; }
void mod_back() { if (g_mod_list.back) g_mod_list.back(g_mod_list.user); }
int mod_side(::Ctx* c, int row, int dir) { return g_mod_list.side ? g_mod_list.side(c, row, dir, g_mod_list.user) : 0; }
int mod_open_list(::Ctx* c, uint64_t item, const ::NxModList* list) {
    if (!list || list->size < sizeof(::NxModList)) return 0;
    g_mod_list = *list;
    OptList l;
    l.pages = std::clamp(list->pages, 1, kListPages);
    for (int i = 0; i < kListPages; ++i) l.titles[i] = list->titles[i];
    l.count = list->count;
    l.page = list->page ? mod_page : nullptr;
    l.label = mod_label;
    l.value = mod_value;
    l.help = mod_help;
    l.pick = mod_pick;
    l.back = mod_back;
    l.side = list->side ? mod_side : nullptr;
    return optmenu_open_list(c, item, l) ? 1 : 0;
}
}  // namespace
// The pick list closes as B on a row closes it (the menu's handler with the answer 3), when it is open. For a pick whose prompt decided
// something the list must not stay over.
// A Load from the pick list is going ahead: the game ends with our menus open, so give back the details box block they hold.
bool optmenu_prompt_up() { return g_prompt != kPromptNone; }

void optmenu_release_help() {
    if (!help_fix_on() || g_help_holds.empty()) return;
    int32_t n = 0;
    for (const auto& h : g_help_holds) {
        n += h.n;
        g_help_released.push_back(h.menu);
    }
    g_help_holds.clear();
    uint64_t fh = 0;
    const int32_t count = help_block();
    if (count == -99 || !rd(g_base + kUiCount, &fh) || !fh) return;
    const int32_t now = std::max(count - n, 0);
    wr<int32_t>(fh + 0xfc, now);
    NXLOG_I(kTag, "Load: details box block %d -> %d, given back for our open menus ([fefw] help_unblock)", count, now);
}
void optmenu_close_list(::Ctx* c) {
    uint64_t vt = 0;
    const uint64_t menu = g_list_menu;
    if (!g_ready || !menu || !rd(menu, &vt) || vt != ptr(&g_mvt2[2]) || !fn_lookup(g_base + kMenuHandle)) return;
    g_prompt = kPromptNone;
    g_list_menu = 0;
    call(c, g_base + kMenuHandle, {menu, kClose});
}
}  // namespace nxrt::games::ObeliskChamber
