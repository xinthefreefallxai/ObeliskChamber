// SPDX-License-Identifier: GPL-3.0-or-later
// [gfx] own_step_log: the hook for ObeliskChamber_own_steps.h, at the start of the function that runs a picture's plan. It only looks, and works with and
// without [gfx] own_renderer.
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

#include "ObeliskChamber_build.h"
#include "ObeliskChamber_own_steps.h"
#include "nxrt/config.h"
#include "nxrt/hooks.h"
#include "nxrt/log.h"

namespace nxrt::games::ObeliskChamber {
namespace {
constexpr const char* kTag = "own";

struct State {
    own_steps::Log log;
    own_steps::Picture picture;
};
std::mutex g_mutex;
std::unique_ptr<State> g_state;                  // while the log is on
uint32_t g_hook = 0;

void say(const std::string& line) { NXLOG_I(kTag, "%s", line.c_str()); }

void start(::Ctx* c, uint64_t, void*) noexcept try {
    std::lock_guard<std::mutex> lk(g_mutex);
    if (!g_state) return;
    bool ok = false;
    const own_read::Addr graph = c->x[0], argument = c->x[3];
    own_read::guarded([&] { ok = own_steps::read(graph, argument, g_state->picture); });
    if (ok) g_state->log.add(g_state->picture, say);
    else g_state->log.unreadable(say);
} catch (...) {                                  // no memory: this picture is not in the log
}
}  // namespace

bool own_read::own_steps_install(const Registrations& hooks) {
    if (g_hook) return true;
    g_state = std::make_unique<State>();
    g_hook = hooks.add_inline(kMain + own_addresses().kEnter, start, nullptr);
    if (!g_hook) {
        g_state.reset();
        NXLOG_W(kTag, "build %s: cannot register step log inline hook at main+%x", g_build.build_id, own_addresses().kEnter);
        return false;
    }
    NXLOG_I(kTag, "[gfx] own_step_log: the plans of the game's pictures go to the log");
    return true;
}

void own_read::own_steps_remove() {
    if (g_hook) hook_remove(g_hook);
    g_hook = 0;
    std::lock_guard<std::mutex> lk(g_mutex);
    if (g_state) g_state->log.sum(say);
    g_state.reset();
}

uint32_t own_read::own_steps_hook() { return g_hook; }

}  // namespace nxrt::games::ObeliskChamber
