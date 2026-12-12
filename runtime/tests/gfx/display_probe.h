// SPDX-License-Identifier: GPL-3.0-or-later
// Probe for the tests that need a real window: can SDL bring its video subsystem up in this process?
//
// platform::init() starts SDL with SDL_INIT_VIDEO, which fails without a display server (a tty or ssh shell with neither
// WAYLAND_DISPLAY nor DISPLAY on Linux: "No available video device"). The windowed cases then SKIP with that reason instead of
// failing; the headless cases in the same files keep running. The probe runs once and is cached. It initialises and quits only the
// video subsystem on its own, so SDL's refcount is back to zero before the case's own platform::init(). Where a display exists
// (always on Windows) it succeeds and changes nothing.
#pragma once
#include <string>

#include <SDL3/SDL.h>

#include "test_framework.h"

namespace gfxtest {

// True if SDL video can initialise here; otherwise false and, if why is non-null, the SDL error text.
inline bool display_available(std::string* why = nullptr) {
    struct Probe {
        bool ok;
        std::string err;
    };
    static const Probe probe = [] {
        Probe p{SDL_InitSubSystem(SDL_INIT_VIDEO), {}};
        if (p.ok) SDL_QuitSubSystem(SDL_INIT_VIDEO);
        else p.err = SDL_GetError();
        return p;
    }();
    if (!probe.ok && why) *why = probe.err;
    return probe.ok;
}

}  // namespace gfxtest

// Skips the running case when there is no display. Expands to a return, so it only works at the top of a case body.
#define REQUIRE_DISPLAY()                                                                                \
    do {                                                                                                 \
        std::string display_why_;                                                                        \
        if (!::gfxtest::display_available(&display_why_)) {                                              \
            const std::string msg_ = "no display: SDL video unavailable (" + display_why_ + ")";         \
            ::nxtest::skip(msg_.c_str());                                                                \
            return;                                                                                      \
        }                                                                                                \
    } while (0)
