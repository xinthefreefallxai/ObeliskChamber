// SPDX-License-Identifier: GPL-3.0-or-later
// What the readers of a scene need of the game's thread, for a thread that reads when the depth pass has already returned (ObeliskChamber_own_scene.cpp).
#pragma once
#include <array>
#include <cstring>

#include "ObeliskChamber_own_reader.h"

namespace nxrt::games::ObeliskChamber::own_read {
constexpr uint32_t kArgumentSlot = 0x58;                             // of the stack at the depth pass's hook: the link to the graph's argument for its passes

// The registers, and the piece of the stack with the pass's task, the links behind it and, further up, that argument.
struct Ticket {
    static constexpr uint32_t kMostStack = 4096;
    static constexpr uint32_t kTaskGraph = own_read::kTaskGraph, kTaskList = 8, kTaskInputs = 56, kTaskArgument = 80;   // the graph's address lies before the task, the others in it
    static constexpr uint32_t kTaskBytes = kTaskArgument + 8, kInputsNext = 24;
    static constexpr uint32_t kArgumentBytes = 136;                  // of it, that any reader looks at
    static constexpr uint32_t kArgumentLinks[] = {0, 8, 16, 24, 32, 48, 64, 128};   // ... and what they follow from there
    static constexpr Addr kCallers = 1 << 16;                        // taken for the frames of those who called the pass where the end of the stack is not known (own_offline): 2 KB in all snapshots
    ::Ctx c = {};
    alignas(16) std::array<uint8_t, kMostStack> stack = {};
    Given given;

    // stack_end: of the thread that records, 0: not known. False: it is not laid out as it always was.
    bool fill(const ::Ctx& from, Addr stack_end = 0) {
        Reader r;
        const Addr low = from.x[31], task = from.x[20], inputs = from.x[21], argument = r.ptr(low, kArgumentSlot);
        // Everything is measured from the stack pointer, so nothing can go over the end of a number.
        if (!r.ok || task < low || task - low > kMostStack || argument < low || argument - low > kMostStack - kArgumentBytes) return false;
        const Addr task_at = task - low, argument_at = argument - low, bytes = argument_at + kArgumentBytes;
        if (task_at < kTaskGraph || task_at % 8 || argument_at % 8 || argument_at < task_at + kTaskBytes || !r.span(low, bytes)) return false;
        if (stack_end && (stack_end < low || stack_end - low < bytes)) return false;       // not this thread's stack
        if (r.ptr(task, kTaskArgument) != argument || r.ptr(task, kTaskInputs) != inputs || r.ptr(task, kTaskInputs + 8) != inputs + kInputsNext) return false;
        // What a reader goes on to from here must not lie on the stack: that would not be in the copy.
        const Addr callers = stack_end ? stack_end - low : kCallers;
        const auto gone = [&](Addr a) { return a >= low && a - low < callers; };
        if (gone(inputs) || gone(r.ptr(task - kTaskGraph, 0)) || gone(r.ptr(task, kTaskList))) return false;
        for (const uint32_t at : kArgumentLinks)
            if (gone(r.ptr(argument, at))) return false;
        if (!r.ok) return false;
        std::memcpy(stack.data(), reinterpret_cast<const void*>(low), bytes);
        const Addr here = reinterpret_cast<Addr>(stack.data()), copy = here + argument_at;
        std::memcpy(stack.data() + kArgumentSlot, &copy, sizeof copy);
        std::memcpy(stack.data() + task_at + kTaskArgument, &copy, sizeof copy);
        std::memcpy(c.x, from.x, sizeof c.x);
        c.x[31] = here;
        c.x[20] = here + task_at;
        return true;
    }
};

// Leaves the depth pass's function at its hook, as its own last instructions would: what it saved of its caller's registers comes back, and its piece of the
// stack goes. The list that it was about to draw stays undrawn; its caller uses no result. False, with nothing changed: the stack is not as that function lays it out.
inline bool leave_depth_pass(::Ctx& c) {
    constexpr uint32_t kFrame = 0x60, kSaved = 0x30, kCallersFrame = 0x20;
    const Addr kReturn = kMain + own_addresses().kDepthReturn;                       // where it was called
    Reader r;
    const Addr low = c.x[31];
    const auto saved = r.get<std::array<Addr, 6>>(low, kSaved);
    if (!r.ok || c.x[29] != low + kSaved || saved[1] != kReturn || saved[0] != low + kFrame + kCallersFrame) return false;
    constexpr uint32_t kOrder[] = {29, 30, 22, 21, 20, 19};
    for (size_t i = 0; i < saved.size(); ++i) c.x[kOrder[i]] = saved[i];
    c.x[31] = low + kFrame;
    c.x[0] = 0;                                                      // nothing was drawn
    return true;
}
}  // namespace nxrt::games::ObeliskChamber::own_read
