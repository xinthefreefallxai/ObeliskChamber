// SPDX-License-Identifier: GPL-3.0-or-later
// [gfx] own_effects_trace: writes what moves the effects, picture by picture, next to the log. For finding out why something in the air hops: a
// still picture does not show it. The reader opens a window of some reads, and everybody who has something to say adds rows while it is open.
#pragma once
#include <atomic>
#include <cstdint>
#include <string>

namespace nxrt::own {
namespace detail {
extern std::atomic<bool> g_trace_open;
}
inline bool trace_open() { return detail::g_trace_open.load(std::memory_order_relaxed); }

// Called once for each read of the effects, before it. Gives its number, from 1. 0: no trace is wanted.
uint64_t trace_read();
// One line without its end. Kept in memory until the window is over. Any thread.
void trace_row(const std::string& row);
// The same clock for all rows, ns.
uint64_t trace_now();
}  // namespace nxrt::own
