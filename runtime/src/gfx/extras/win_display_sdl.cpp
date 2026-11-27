// SPDX-License-Identifier: GPL-3.0-or-later
// Display HDR query on Linux (win_display.h), the SDL3 twin of win_display.cpp (DXGI + CCD, Windows only). Everything comes from SDL:
//   the display of the window (SDL_GetDisplayForWindow; the primary display without a window) gives the name and whether it has HDR on
//   (SDL_PROP_DISPLAY_HDR_ENABLED_BOOLEAN);
//   the window's properties give the SDR white level (SDL_PROP_WINDOW_SDR_WHITE_LEVEL_FLOAT, 1.0 = 80 nits in scRGB terms, so nits =
//   level * 80) and the HDR headroom (SDL_PROP_WINDOW_HDR_HEADROOM_FLOAT, the extra range above SDR white, 1.0 when HDR is off).
// SDL does not report the panel's luminance: the peak is headroom * SDR white, the minimum and full-frame values stay 0 (unknown), which the
// callers already treat as "not reported" (hdr_resolve_levels falls back to its configured levels). The first argument is the SDL_Window*
// (Windows: the HWND); null: the primary display. The video subsystem must be up; if it is not the answer is "not valid". Never throws.
#include <SDL3/SDL_video.h>

#include <cstdio>

#include "extras/win_display.h"
#include "nxrt/platform.h"

namespace nxrt::extras {

bool query_display_hdr(void* window_handle, DisplayHdrInfo* out) {
    if (!out) return false;
    *out = DisplayHdrInfo{};
    SDL_Window* win = static_cast<SDL_Window*>(window_handle);
    if (!win) win = static_cast<SDL_Window*>(platform::native_window());   // the game's window when the caller has none to name
    const SDL_DisplayID display = win ? SDL_GetDisplayForWindow(win) : SDL_GetPrimaryDisplay();
    if (!display) {
        std::snprintf(out->how, sizeof out->how, "SDL: no display (%s)", SDL_GetError());
        return false;
    }
    if (const char* name = SDL_GetDisplayName(display)) std::snprintf(out->monitor, sizeof out->monitor, "%s", name);

    bool hdr = SDL_GetBooleanProperty(SDL_GetDisplayProperties(display), SDL_PROP_DISPLAY_HDR_ENABLED_BOOLEAN, false);
    float white_level = 1.0f, headroom = 1.0f;
    if (win) {
        const SDL_PropertiesID wp = SDL_GetWindowProperties(win);
        // the window's own state wins: it can differ from the display's while the window sits on another output
        hdr = SDL_GetBooleanProperty(wp, SDL_PROP_WINDOW_HDR_ENABLED_BOOLEAN, hdr);
        white_level = SDL_GetFloatProperty(wp, SDL_PROP_WINDOW_SDR_WHITE_LEVEL_FLOAT, 1.0f);
        headroom = SDL_GetFloatProperty(wp, SDL_PROP_WINDOW_HDR_HEADROOM_FLOAT, 1.0f);
    }
    if (!(white_level > 0.0f)) white_level = 1.0f;
    if (!(headroom >= 1.0f)) headroom = 1.0f;
    out->sdr_white_nits = white_level * 80.0f;
    out->hdr_enabled = hdr;
    out->max_nits = hdr ? headroom * out->sdr_white_nits : 0.0f;   // unknown without HDR (the DXGI twin reports the panel's own peak)
    out->valid = true;
    std::snprintf(out->how, sizeof out->how, "SDL3: HDR %s, SDR white %.2f, headroom %.2f", hdr ? "on" : "off", white_level, headroom);
    return true;
}

}  // namespace nxrt::extras
