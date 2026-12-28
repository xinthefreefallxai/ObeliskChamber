// SPDX-License-Identifier: GPL-3.0-or-later
// Fire Emblem: Fortune's Weave: a "Recomp Options" entry in the game's own + menu, under System ([fefw] system_menu_entry, default on).
// It opens the native settings screen (ObeliskChamber_optmenu.cpp, [fefw] native_options) or, without it, the F1 settings menu. No lifted-code site is needed: everything goes through the game's vtables.
//
// The game's menus (main of update 131072, 1.2.0's in ObeliskChamber_build.h; names after the community decompilation's, addresses are 131072's):
//   game::menu::BasicMenuItem      vtable slots: 0/1 destructors, 2 GetText() -> const char* (UTF-8), 3 GetMid(), 25 ACall() -> int, 41 PlayDecideSe()
//   SystemMenuItem_System::ACall   0x188b930  makes the "SubMenu" (0x171fa20) under the menu's root, then for each entry allocates the item
//                                             (HeapManager::Allocate 0x652310, heap = *[GOT 0x2169fa8]), fills it and calls
//                                             BasicMenu::AddItem (0x1714cc0): Config, MouseGuide, Restart, RestartBeforeBattle, ExitTitle.
//                                             Returns 10 when it opened the sub menu.
//   vtables                        System 0x2127818, Config 0x2128c88, MouseGuide 0x2128ee8, ExitTitle 0x2129828 (71 slots each)
//   an item of 0x90 bytes          +0 vtable, +8 its menu (set by AddItem), +0x10.. zero, +0x50 = 1, +0x51 = 1 (shown), +0x52 = 1 (ready)
//   process tree (0x657fd0)        a new process becomes its parent's +0x28 (the newest child); BasicMenu's items: vectors at +0xe8 and +0x100
//   ACall results (PlayACallSe)    1 = refused (the "NG" sound), 2 = decided, 9 / 10 = opened something; 0 = nothing, no sound
//
// So: slot 25 of the System item's vtable points at a host thunk that runs the game's function and then adds our items to the sub
// menu it made: Recomp Options after the game's Options entry, and Quit Game at the end ([fefw] system_menu_quit, default on). That item is the MouseGuide item's shape with a vtable of its own (a copy with GetText and ACall replaced by thunks):
// its text is ours (no message file needed) and A opens the overlay, which takes the pad while it is up (gfx/overlay.cpp).
#include <atomic>
#include <cstdint>
#include <cstring>

#include "ObeliskChamber_game.h"
#include "ObeliskChamber_build.h"
#include "nxrt/abi.h"
#include "nxrt/config.h"
#include "nxrt/dispatch.h"
#include "nxrt/log.h"
#include "nxrt/memory.h"
#include "nxrt/play.h"

namespace nxrt::games::ObeliskChamber {
namespace {
constexpr const char* kTag = "fefw.sysmenu";
const auto& kSystemACall = g_build.sysmenu.kSystemACall;
const auto& kAllocate = g_build.sysmenu.kAllocate;
const auto& kAddItem = g_build.sysmenu.kAddItem;
const auto& kHeapGot = g_build.sysmenu.kHeapGot;
const auto& kVtSystem = g_build.sysmenu.kVtSystem;
const auto& kVtMouseGuide = g_build.sysmenu.kVtMouseGuide;
const auto& kVtExitTitle = g_build.sysmenu.kVtExitTitle;
// The menu item base class has 56 virtual functions, the System menu's item classes 71 (Draw goes on to slots 63 to 65): the copy has to
// hold all of them.
constexpr int kSlots = 71, kSlotGetText = 2, kSlotACall = 25, kSlotDecideSe = 41;
constexpr uint64_t kItemBytes = 0x90, kItemMenu = 0x8, kItemReady = 0x52;
constexpr uint64_t kMenuRoot = 0x98, kProcChild = 0x28;
const auto& kMenuItems = g_build.menu.kMenuItems;
const auto& kMenuItems2 = g_build.menu.kMenuItems2;
constexpr uint32_t kOpenedSubMenu = 10;

uint64_t g_base = 0;
bool g_on = true, g_quit_on = true, g_done = false, g_failed = false;
uint64_t g_vt[2 + kSlots] = {};          // the entry's vtable: offset-to-top, type info, then the slots (a copy of MouseGuide's)
uint64_t g_vt_quit[2 + kSlots] = {};     // Quit Game's: the same copy with its own GetText and ACall
uint64_t g_thunk_system = 0;
std::atomic<uint64_t> g_added{0}, g_opened{0};
const char kLabel[] = "Recomp Options";   // UTF-8: the game showed only "R" for a UTF-16 string
const char kQuitLabel[] = "Quit Game";
std::atomic<uint64_t> g_quit_asked{0};

template <class T> bool rd(uint64_t a, T* out) {
    if (!a || !mem::is_mapped(a, sizeof(T))) return false;
    std::memcpy(out, reinterpret_cast<const void*>(a), sizeof(T));
    return true;
}
template <class T> void wr(uint64_t a, T v) { std::memcpy(reinterpret_cast<void*>(a), &v, sizeof(T)); }

// fn(a0..a3) on the guest thread; the registers are put back, the result is returned.
uint64_t call(::Ctx* c, uint64_t fn, uint64_t a0, uint64_t a1 = 0, uint64_t a2 = 0, uint64_t a3 = 0) {
    const ::Ctx saved = *c;
    c->x[0] = a0, c->x[1] = a1, c->x[2] = a2, c->x[3] = a3;
    dispatch_call(c, fn);
    const uint64_t r = c->x[0];
    *c = saved;
    return r;
}

// Moves the last element of the pointer vector at `vec` (begin, end) to index `to`, when it is `item`.
void move_last(uint64_t vec, uint64_t item, uint64_t to) {
    uint64_t b = 0, e = 0, last = 0;
    if (!rd(vec, &b) || !rd(vec + 8, &e) || e <= b || ((e - b) & 7)) return;
    const uint64_t n = (e - b) / 8;
    if (n < to + 2 || !mem::is_mapped(b, e - b) || !rd(e - 8, &last) || last != item) return;
    uint64_t* p = reinterpret_cast<uint64_t*>(b);
    std::memmove(p + to + 1, p + to, (n - 1 - to) * 8);
    p[to] = item;
}

// Whether the game's Return to Title is in the menu's item list. Not only the last item: a mod hooking SystemMenuItem_System::ACall adds
// its own entry after it (issue 449).
bool has_exit_title(uint64_t menu) {
    uint64_t b = 0, e = 0;
    if (!rd(menu + kMenuItems, &b) || !rd(menu + kMenuItems + 8, &e) || e <= b || ((e - b) & 7) || !mem::is_mapped(b, e - b)) return false;
    for (uint64_t p = b; p < e; p += 8) {
        uint64_t item = 0, vt = 0;
        if (rd(p, &item) && rd(item, &vt) && vt == g_base + kVtExitTitle) return true;
    }
    return false;
}

void add_entry(::Ctx* c, uint64_t system_item) {
    uint64_t menu = 0, root = 0, sub = 0, heap_var = 0, heap = 0;
    if (!rd(system_item + kItemMenu, &menu) || !menu) return;
    if (rd(menu + kMenuRoot, &root) && root) menu = root;
    // the sub menu just made is the root's newest child; the game's Return to Title is in it
    if (!rd(menu + kProcChild, &sub) || !sub || !has_exit_title(sub)) {
        static std::atomic<bool> told{false};
        if (!told.exchange(true)) NXLOG_W(kTag, "the System sub menu is not where it was expected: no entries added");
        return;
    }
    if (!rd(g_base + kHeapGot, &heap_var) || !rd(heap_var, &heap) || !heap) return;
    auto make = [&](const uint64_t* vt) -> uint64_t {   // an item of the MouseGuide shape with our vtable, added at the end of the sub menu
        const uint64_t item = call(c, g_base + kAllocate, heap, kItemBytes, 16, 0);
        if (!item || !mem::is_mapped(item, kItemBytes)) return 0;
        std::memset(reinterpret_cast<void*>(item), 0, kItemBytes);
        wr<uint64_t>(item, reinterpret_cast<uint64_t>(vt));
        wr<uint16_t>(item + 0x50, 0x0101);
        wr<uint8_t>(item + kItemReady, 1);
        call(c, g_base + kAddItem, sub, item);
        return item;
    };
    if (g_on) {
        const uint64_t item = make(&g_vt[2]);
        if (!item) return;
        // straight after the game's own options entry (the first one)
        move_last(sub + kMenuItems, item, 1);
        move_last(sub + kMenuItems2, item, 1);
    }
    if (g_quit_on) make(&g_vt_quit[2]);   // the last entry, after Return to Title and any a mod added
    if (g_added.fetch_add(1) == 0)
        NXLOG_I(kTag, "System menu entries added:%s%s", g_on ? " Recomp Options" : "", g_quit_on ? " Quit Game" : "");
}

// SystemMenuItem_System::ACall: the game's, then our entry
void system_acall(::Ctx* c) {
    const uint64_t item = c->x[0];
    const uint64_t lr = c->x[30], fn = c->fn;
    dispatch_call(c, g_base + kSystemACall);
    c->x[30] = lr;
    c->fn = fn;
    const uint64_t ret = c->x[0];
    if (static_cast<uint32_t>(ret) == kOpenedSubMenu && (g_on || g_quit_on)) add_entry(c, item);
    c->x[0] = ret;
}

void entry_text(::Ctx* c) { c->x[0] = reinterpret_cast<uint64_t>(kLabel); }
void quit_text(::Ctx* c) { c->x[0] = reinterpret_cast<uint64_t>(kQuitLabel); }

// Quit Game: the game's own yes / no dialog with our message (ObeliskChamber_optmenu.cpp optmenu_ask_quit). Without it (native_options off,
// the message files not edited, another build): the decide sound and the overlay's quit prompt (ObeliskChamber_menu.cpp). Either Yes exits
// as the F1 menu's Quit game does. The game's menu stays as it is under the overlay, which takes the pad while it is up.
void quit_acall(::Ctx* c) {
    const uint64_t item = c->x[0];
    uint8_t ready = 0;
    if (!rd(item + kItemReady, &ready) || ready != 1) {
        c->x[0] = 1;
        return;
    }
    if (optmenu_ask_quit(c, item)) {   // the game's own yes / no dialog, as its Return to Title entry opens one
        c->x[0] = 12;
        return;
    }
    if (g_quit_asked.fetch_add(1) == 0) NXLOG_I(kTag, "Quit Game: the overlay's quit prompt is shown (the game's dialog is not available)");
    call(c, g_vt_quit[2 + kSlotDecideSe], item);
    menu_ask_quit();
    play::open_settings_menu();
    c->x[0] = 0;
}

void entry_acall(::Ctx* c) {
    const uint64_t item = c->x[0];
    uint8_t ready = 0;
    if (!rd(item + kItemReady, &ready) || ready != 1) {
        c->x[0] = 1;
        return;
    }
    g_opened.fetch_add(1);
    if (optmenu_open(c, item)) {      // the native screen (ObeliskChamber_optmenu.cpp), opened as the game's own Options entry opens its screen
        c->x[0] = 9;
        return;
    }
    call(c, g_vt[2 + kSlotDecideSe], item);
    play::open_settings_menu();
    c->x[0] = 0;      // nothing for the game's menu to do: it stays as it is under the overlay
}
}  // namespace

void sysmenu_install(uint64_t base) {
    g_base = base;
    g_on = config_get_bool("fefw", "system_menu_entry", true);
    g_quit_on = config_get_bool("fefw", "system_menu_quit", true);
}

// Main thread, once per frame: patches the vtable once the game's data is there (the modules are not loaded at install).
void sysmenu_frame() {
    if (g_done || g_failed || !(g_on || g_quit_on) || !g_base) return;
    const uint64_t slot = g_base + kVtSystem + kSlotACall * 8;
    uint64_t cur = 0, text = 0;
    if (!rd(slot, &cur) || !cur) return;
    if (cur != g_base + kSystemACall || !mem::is_mapped(g_base + kVtMouseGuide - 16, sizeof g_vt) ||
        !rd(g_base + kVtMouseGuide + kSlotGetText * 8, &text) || !fn_lookup(g_base + kSystemACall)) {
        g_failed = true;
        NXLOG_W(kTag, "this build's System menu is not the one this was written for (slot 0x%llx): no Recomp Options entry", static_cast<unsigned long long>(cur));
        return;
    }
    std::memcpy(g_vt, reinterpret_cast<const void*>(g_base + kVtMouseGuide - 16), sizeof g_vt);
    for (int i = 0; i < kSlots; ++i) {
        if (fn_lookup(g_vt[2 + i])) continue;
        g_failed = true;
        NXLOG_W(kTag, "slot %d of the menu item vtable is not a function (0x%llx): no Recomp Options entry", i, static_cast<unsigned long long>(g_vt[2 + i]));
        return;
    }
    g_vt[2 + kSlotGetText] = hle_register("fefw.sysmenu.entry_text", entry_text);
    g_vt[2 + kSlotACall] = hle_register("fefw.sysmenu.entry_acall", entry_acall);
    std::memcpy(g_vt_quit, g_vt, sizeof g_vt_quit);
    g_vt_quit[2 + kSlotGetText] = hle_register("fefw.sysmenu.quit_text", quit_text);
    g_vt_quit[2 + kSlotACall] = hle_register("fefw.sysmenu.quit_acall", quit_acall);
    g_thunk_system = hle_register("fefw.sysmenu.system_acall", system_acall);
    mem::protect(slot & ~0xfffull, 0x1000, mem::Prot::RW);
    wr<uint64_t>(slot, g_thunk_system);
    g_done = true;
    NXLOG_I(kTag, "System menu hooked: + > System gets%s%s ([fefw] system_menu_entry, system_menu_quit)", g_on ? " Recomp Options" : "",
            g_quit_on ? " Quit Game" : "");
}
}  // namespace nxrt::games::ObeliskChamber
