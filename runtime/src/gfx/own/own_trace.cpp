// SPDX-License-Identifier: GPL-3.0-or-later
// The rows of [gfx] own_effects_trace (nxrt/own_trace.h).
#include "nxrt/own_trace.h"

#include <chrono>
#include <cstdio>
#include <mutex>

#include "nxrt/config.h"
#include "nxrt/log.h"

namespace nxrt::own {
namespace detail {
std::atomic<bool> g_trace_open{false};
}
namespace {
constexpr uint64_t kReads = 120, kAfter = 8;           // of a window, and until its file is written: the last pictures are still being drawn
constexpr uint32_t kWindows = 6;
constexpr size_t kMost = 256u << 20;
std::mutex g_mutex;                                    // of all below
std::string g_rows;
uint64_t g_reads = 0, g_ends = 0;
uint32_t g_windows = 0;

void write() {
    const char* log = log_path();
    const std::string path = std::string(log && *log ? log : "nxrt.log") + ".effects" + std::to_string(g_windows) + ".csv";
    if (std::FILE* f = std::fopen(path.c_str(), "wb")) {
        const bool all = std::fwrite(g_rows.data(), 1, g_rows.size(), f) == g_rows.size();
        std::fclose(f);
        NXLOG_I("own", "effects' trace: %zu bytes in %s%s", g_rows.size(), path.c_str(), all ? "" : ", not complete");
    } else {
        NXLOG_W("own", "effects' trace: cannot write %s", path.c_str());
    }
    g_rows = {};
}
}  // namespace

uint64_t trace_now() { return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()); }

uint64_t trace_read() {
    static const int every = config_get_int("gfx", "own_effects_trace", 0);
    if (every <= 0) return 0;
    std::lock_guard<std::mutex> lk(g_mutex);
    ++g_reads;
    if (g_ends) {
        if (g_reads < g_ends) return g_reads;
        detail::g_trace_open = false;
        g_ends = 0;
        write();
    } else if (g_windows < kWindows && g_reads % static_cast<uint64_t>(every) == 0) {
        ++g_windows;
        g_ends = g_reads + kReads + kAfter;
        detail::g_trace_open = true;
    }
    return g_reads;
}

void trace_row(const std::string& row) {
    std::lock_guard<std::mutex> lk(g_mutex);
    if (!g_ends || g_rows.size() + row.size() > kMost) return;
    g_rows += row;
    g_rows += '\n';
}
}  // namespace nxrt::own
