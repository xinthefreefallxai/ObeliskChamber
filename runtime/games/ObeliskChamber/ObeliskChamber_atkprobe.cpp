// SPDX-License-Identifier: GPL-3.0-or-later
// Fire Emblem: Fortune's Weave, a debug probe for the Continue-load audio crash ([fefw] atk_rx_trace, off by default). The crash is a call
// to 0x0 on the sound thread (return address 0x2a8ce8): a started voice is mixed while its output receiver (voice +384, with the type at
// +392) is NULL. With [memory] unmapped_access = zero the vtable read through NULL returns 0 and the virtual call goes to 0 (on the console
// it would fault at that read). Two entry hooks:
//   - the voice's SetOutputReceiver (0x2a8b00: x0 = the voice, x1 = the receiver, x2 = the type): each call that sets NULL is logged with
//     the voice's started flag (+217) and dirty bits (+232);
//   - the voice's start (0x2a76b0, x0 = the voice): a start while the voice's receiver is NULL with type 1 (what the mix calls through)
//     is logged; that is the voice the mix will crash on.
// Each line has the thread (log prefix) and three guest return addresses (x30, then two frames up through x29; after a tail call x30 is
// already the caller's caller). A crash report's x2 is voice +268, so the crashing voice can be matched. The hooks always let the
// function run; logging on the sound threads changes their timing, so a run without the crash proves nothing.
// The sites are not in main.sites (an entry hook there costs every player: the function and its callers lose register locals, and Set up
// lifts again): a test build adds `entryhook 0x71002a8b00` and `entryhook 0x71002a76b0` to its main.sites or to a mod's exefs .sites.
// Each hook logs its first call, so a build without the sites shows no "first call" line.
#ifdef _WIN32
#include <windows.h>
#endif

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "nxrt/abi.h"
#include "nxrt/config.h"
#include "nxrt/hooks.h"
#include "nxrt/log.h"
#include "nxrt/os/fault.h"

#include "ObeliskChamber_build.h"

namespace nxrt::games::ObeliskChamber {

namespace {

constexpr const char* kTag = "fefw.atkrx";
const auto& kSetOutputReceiver = g_build.atkprobe.kSetOutputReceiver;   // voice SetOutputReceiver(voice, receiver, type)
const auto& kVoiceStart = g_build.atkprobe.kVoiceStart;   // voice start(voice)
constexpr int kMaxLines = 20000;                    // log lines in all; then the probe only counts

std::atomic<int> g_lines{0};
std::atomic<uint64_t> g_dropped{0};
std::atomic<bool> g_seen_set{false}, g_seen_start{false};

// n bytes of guest memory; never faults (the hooks run on game threads during loads, when pages come and go).
bool peek(uint64_t addr, void* out, size_t n) {
#ifdef _WIN32
    SIZE_T got = 0;
    return addr && ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<LPCVOID>(static_cast<uintptr_t>(addr)), out, n, &got) && got == n;
#else
    // POSIX: a guarded copy (os::fault_guarded returns false when the read faulted and nothing repaired it).
    struct A { const void* src; void* dst; size_t n; } a{reinterpret_cast<const void*>(static_cast<uintptr_t>(addr)), out, n};
    return addr && nxrt::os::fault_guarded([](void* p) { auto* x = static_cast<A*>(p); std::memcpy(x->dst, x->src, x->n); }, &a);
#endif
}

bool take_line() {
    if (g_lines.fetch_add(1, std::memory_order_relaxed) < kMaxLines) return true;
    const uint64_t d = g_dropped.fetch_add(1, std::memory_order_relaxed) + 1;
    if ((d & (d - 1)) == 0) NXLOG_I(kTag, "line cap reached: %llu more events not logged", static_cast<unsigned long long>(d));
    return false;
}

// "0x<x30> <- 0x<frame 1> <- 0x<frame 2>" from the hooked function's entry (x29 is still the caller's frame there).
void callers(::Ctx* c, char* buf, size_t n) {
    uint64_t frame = c->x[29], up1 = 0, up2 = 0, next = 0;
    if (peek(frame + 8, &up1, 8) && peek(frame, &next, 8)) peek(next + 8, &up2, 8);
    std::snprintf(buf, n, "0x%llx <- 0x%llx <- 0x%llx", static_cast<unsigned long long>(c->x[30]), static_cast<unsigned long long>(up1),
                  static_cast<unsigned long long>(up2));
}

void first_call(std::atomic<bool>& seen, const char* what) {
    if (!seen.exchange(true, std::memory_order_relaxed)) NXLOG_I(kTag, "first call of the %s hook", what);
}

int hook_set_receiver(::Ctx* c, uint64_t, void*) {
    first_call(g_seen_set, "SetOutputReceiver");
    const uint64_t voice = c->x[0];
    if (c->x[1] != 0 || !take_line()) return 0;
    uint8_t started = 0;
    uint32_t dirty = 0;
    const bool ok = peek(voice + 217, &started, 1) && peek(voice + 232, &dirty, 4);
    char from[96];
    callers(c, from, sizeof from);
    if (ok)
        NXLOG_I(kTag, "set NULL: voice 0x%llx type %llu started=%u dirty=0x%x, from %s", static_cast<unsigned long long>(voice),
                static_cast<unsigned long long>(c->x[2]), static_cast<unsigned>(started), dirty, from);
    else
        NXLOG_I(kTag, "set NULL: voice 0x%llx type %llu (fields not readable), from %s", static_cast<unsigned long long>(voice),
                static_cast<unsigned long long>(c->x[2]), from);
    return 0;
}

int hook_start(::Ctx* c, uint64_t, void*) {
    first_call(g_seen_start, "voice start");
    const uint64_t voice = c->x[0];
    uint64_t rx = 1, type = 0;
    if (!peek(voice + 384, &rx, 8) || !peek(voice + 392, &type, 8) || rx != 0 || type != 1 || !take_line()) return 0;
    char from[96];
    callers(c, from, sizeof from);
    NXLOG_I(kTag, "START WITH NULL RECEIVER: voice 0x%llx, from %s", static_cast<unsigned long long>(voice), from);
    return 0;
}

}  // namespace

void atkprobe_start(uint64_t base) {
    if (!config_get_bool("fefw", "atk_rx_trace", false)) return;
    hook_add_entry(base + kSetOutputReceiver, &hook_set_receiver);
    hook_add_entry(base + kVoiceStart, &hook_start);
    NXLOG_I(kTag, "[fefw] atk_rx_trace on: NULL audio output receivers are logged (needs the test build's entry hook sites at 0x%llx and "
            "0x%llx; each hook logs its first call)", static_cast<unsigned long long>(base + kSetOutputReceiver),
            static_cast<unsigned long long>(base + kVoiceStart));
}

}  // namespace nxrt::games::ObeliskChamber
