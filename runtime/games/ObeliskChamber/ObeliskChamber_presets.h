// SPDX-License-Identifier: GPL-3.0-or-later
// Fire Emblem: Fortune's Weave: the graphics presets (Low, Handheld, Medium, High, Ultra) and the output sizes the menus offer.
//
// A preset writes all seven keys so it still matches after switching back to Game. Native ignores reflections on the older update.
// The menus show Custom when no preset matches.
// Output size, the upscaler and frame generation are left alone: they depend on the display and the GPU, not on how much detail is wanted.
//
//            [fefw] render_ratio   [fefw] shadow_size   [fefw] quality
//   Low      0.5 (half per side)   1024                 handheld (the handheld config's lighter shadows and effects)
//   Handheld handheld (below)      0 (the game's own)   handheld      (so 1536: the handheld config's shadow size)
//   Medium   0 (the game's own)    0 (the game's own)   console       = the defaults: the console's settings
//   High     0.67                  2048                 docked
//   Ultra    1.0 (native, DLAA)    2048                 docked
//
// No preset goes above 2048 shadows (Kai, Dec 22 2026): 4096 and 8192 cost a lot for what they show, so they are the player's own choice.
//
// and the graphics data (ObeliskChamber_detail.cpp, applies at the next start):
//            [fefw] reflections    ambient_occlusion    crowd_detail    scenery_detail
//   Low      reduced (8 steps)     0                    reduced         reduced
//   Handheld reduced (8 steps)     0                    full            reduced
//   others   full                  1                    full            full
//
// Handheld is for handheld PCs. The console's handheld mode draws the 3D picture at 960x540 and upscales it to 1080p; render_ratio = handheld
// does that on any output (handheld_render_ratio): 75% on a 720p output (a Steam Deck's screen), 50% on 1080p and larger ones. Its crowds stay
// full: the reduced ones gave lower 1% lows in our desktop test (Dec 2026, 3 runs a side). Not measured on a handheld yet.
//
// The launcher has the same table (launcher/src/pages/settings.js PRESETS) and runtime/docs/config/game-options.md describes it,
// and recomplauncher.json (the preset setting) writes the same values: keep the four in step.
// The launcher's first Set up on a handheld writes the Handheld row too (HANDHELD_PRESET in launcher/src-tauri/src/settings.rs).
#pragma once

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "ObeliskChamber_build.h"
#include "nxrt/config.h"
#include "nxrt/platform.h"
#include "nxrt/menu_i18n.h"
#include "nxrt/nvn_backend.h"
#include "nxrt/own_scene.h"

namespace nxrt::games::ObeliskChamber {

inline constexpr const char* kRendererNames[] = {"Game", "{renderer}"};
inline constexpr const char* kRendererVals[] = {"0", "1"};
inline constexpr const char* kGlowNames[] = {"Wide (Console)", "Narrow"};
inline constexpr const char* kGlowVals[] = {"console", "picture"};

// Game is a renderer name here, but a translated tab title elsewhere in F1.
inline const char* option_label(const char* const* names, int i) {
    return names == kRendererNames && i == 0 ? names[i] : gfx::tr(names[i]);
}

// Comparing pictures does not change the renderer or the settings it accepts.
inline const char* scene_view_note() {
    if (const char* problem = own::start_problem()) return problem;
    return own::enabled() && !own::wanted() ? "The comparison view shows Game. Switch back to {renderer} to see glow changes." : nullptr;
}

inline const char* scene_setting_reason(std::string_view key) {
    const char* problem = own::start_problem();
    const bool native = own::enabled() && !problem;
    if (!native && key == "own_glow_width")
        return problem ? problem : "Game sets glow width in pixels. Choose {renderer} and restart to adjust it.";
    if (native && key == "reflections" && (!g_build.own || !own_addresses().draws_water_reflections()))
        return "{renderer} uses room reflections on this update. Nearby reflections need 1.2.0.";
    if (key == "shading_rate" && nvn::backend_installed() && !nvn::backend_shading_rate_supported())
        return "This GPU or driver does not support scene shading rate.";
    return nullptr;
}

// Vertical pairs are optional. Keep them last so both menus can omit them on those GPUs.
inline constexpr const char* kRateVals[] = {"off", "scene:2x1", "scene:2x2", "scene:1x2"};
inline int scene_rate_count() {
    return !nvn::backend_installed() || nvn::backend_shading_rate_supported(1, 2) ? 4 : 3;
}
inline const char* scene_rate_help() {
    if (own::running()) return "{renderer} shades opaque scenery in groups of 2 or 4 pixels. Fine detail can soften. Applies immediately.";
    return nvn::backend_shading_rate_ready()
        ? "Shades 3D surfaces in groups of 2 or 4 pixels. Fine detail can soften. Applies immediately."
        : "Shades 3D surfaces in groups of 2 or 4 pixels. Fine detail can soften. Restart to enable shading rate in Game.";
}

// Restore Defaults also prepares the renderer that will run after a restart.
enum class OptionReset { SaveOnly, Apply };
inline OptionReset option_reset(const char* section, const char* key) {
    if (std::string_view(config_source(section, key)) == "env") return OptionReset::SaveOnly;
    return scene_setting_reason(key) ? OptionReset::SaveOnly : OptionReset::Apply;
}

inline void apply_glow() {
    own::set_glow_as_drawn(own::configured_glow_as_drawn());
}

// A memory retry reuses the current glow width without reloading the ini. An override keeps the running value.
template<class Write>
inline bool save_option_default(const char* section, const char* key, const char* value, Write write) {
    if (!write(section, key, value)) return false;
    if (std::string_view(key) == "own_glow_width" && std::string_view(config_source(section, key)) != "env") apply_glow();
    return true;
}

struct GraphicsPreset {
    const char* name;
    const char* render_ratio;
    const char* shadow_size;
    const char* quality;
    const char* reflections;          // the graphics data keys: the game's own files at the next start
    const char* ambient_occlusion;
    const char* crowd_detail;
    const char* scenery_detail;
};
inline constexpr GraphicsPreset kGraphicsPresets[] = {
    {"Low", "0.5", "1024", "handheld", "reduced", "0", "reduced", "reduced"},
    {"Handheld", "handheld", "0", "handheld", "reduced", "0", "full", "reduced"},
    {"Medium", "0", "0", "console", "full", "1", "full", "full"},
    {"High", "0.67", "2048", "docked", "full", "1", "full", "full"},
    {"Ultra", "1.0", "2048", "docked", "full", "1", "full", "full"},
};
// [fefw] render_ratio = handheld: the render size per side as a share of an output `out_h` lines high. 540 lines, never under half the output.
inline double handheld_render_ratio(int out_h) { return out_h > 0 ? std::clamp(540.0 / out_h, 0.5, 1.0) : 0.5; }
inline bool render_ratio_is_handheld(std::string v) {
    for (char& c : v) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
    return v == "handheld";
}
// The seven keys a preset writes, in the order of GraphicsPreset's fields after the name.
inline constexpr const char* kPresetKeys[7] = {"render_ratio", "shadow_size", "quality", "reflections", "ambient_occlusion", "crowd_detail",
                                               "scenery_detail"};
inline const char* preset_value(const GraphicsPreset& p, int i) {
    const char* const v[7] = {p.render_ratio, p.shadow_size, p.quality, p.reflections, p.ambient_occlusion, p.crowd_detail, p.scenery_detail};
    return v[i];
}
inline constexpr const char* kPresetDefaults[7] = {"0", "0", "console", "full", "1", "full", "full"};
inline constexpr int kGraphicsPresetCount = static_cast<int>(sizeof kGraphicsPresets / sizeof kGraphicsPresets[0]);

// Stop at the first failed edit. Both menus must report partial saves even when the last key would succeed.
template <class Write>
int save_graphics_preset(const GraphicsPreset& p, Write write) {
    for (int i = 0; i < 7; ++i)
        if (!write(i, preset_value(p, i))) return i;
    return 7;
}

namespace preset_detail {
inline bool same_number(const std::string& a, const char* b) { return std::atof(a.c_str()) == std::atof(b); }
inline bool same_text(std::string a, const char* b) {
    for (char& c : a) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
    return a == b;
}
inline bool same_bool(std::string a, const char* b) {
    for (char& c : a) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
    const bool on = !(a == "0" || a == "false" || a == "off" || a == "no");
    return on == (b[0] == '1');
}
// A render scale: a number, or the word handheld (which is not the number 0).
inline bool same_ratio(const std::string& a, const char* b) {
    const bool ha = render_ratio_is_handheld(a), hb = render_ratio_is_handheld(b);
    return ha || hb ? ha == hb : same_number(a, b);
}
}  // namespace preset_detail

// The preset ObeliskChamber.ini holds now, -1 for none (Custom).
inline int graphics_preset_current() {
    const bool skip_reflections = scene_setting_reason("reflections") != nullptr;
    const std::string ratio = config_get_str("fefw", "render_ratio", "0");
    const std::string shadow = config_get_str("fefw", "shadow_size", "0");
    const std::string quality = config_get_str("fefw", "quality", "console");
    const std::string refl = config_get_str("fefw", "reflections", "full"), ao = config_get_str("fefw", "ambient_occlusion", "1");
    const std::string crowd = config_get_str("fefw", "crowd_detail", "full"), scenery = config_get_str("fefw", "scenery_detail", "full");
    for (int i = 0; i < kGraphicsPresetCount; ++i) {
        const GraphicsPreset& p = kGraphicsPresets[i];
        if (preset_detail::same_ratio(ratio, p.render_ratio) && preset_detail::same_number(shadow, p.shadow_size) &&
            preset_detail::same_text(quality, p.quality) && (skip_reflections || preset_detail::same_text(refl, p.reflections)) &&
            preset_detail::same_bool(ao, p.ambient_occlusion) && preset_detail::same_text(crowd, p.crowd_detail) &&
            preset_detail::same_text(scenery, p.scenery_detail))
            return i;
    }
    return -1;
}

// ---- output sizes ------------------------------------------------------------------------------------------------------------------------
// The [fefw] output values the menus list, grouped by shape. A shape wider than 16:9 needs [fefw] ultrawide = auto (the default) to widen
// the 3D view; above 3840 x 2160 the shape is kept and drawn smaller (ObeliskChamber_res.cpp), and the window scales it up.
struct OutputChoice {
    const char* value;   // [fefw] output
    const char* shape;   // "16:9", "21:9", "32:9", "" (screen, console, window)
    const char* size;    // "2560 x 1080"
    const char* note;    // "" or what it is drawn at
};
inline constexpr OutputChoice kOutputChoices[] = {
    {"screen", "", "Screen Resolution", "your display's size, any shape"},   // first: what a new install and Restore Defaults use
    {"console", "", "Console", "the game's choice: 1440p docked"},
    {"720p", "16:9", "1280 x 720", ""},
    {"1080p", "16:9", "1920 x 1080", ""},
    {"1440p", "16:9", "2560 x 1440", ""},
    {"2160p", "16:9", "3840 x 2160", ""},
    {"2560x1080", "21:9", "2560 x 1080", ""},
    {"3440x1440", "21:9", "3440 x 1440", ""},
    {"3840x1600", "21:9", "3840 x 1600", ""},
    {"5120x2160", "21:9", "5120 x 2160", "drawn at 3840 x 1620"},
    {"3840x1080", "32:9", "3840 x 1080", ""},
    {"5120x1440", "32:9", "5120 x 1440", "drawn at 3840 x 1080"},
    {"window", "", "The window's size", "at start, any shape"},
};
inline constexpr int kOutputChoiceCount = static_cast<int>(sizeof kOutputChoices / sizeof kOutputChoices[0]);

// The display the window is on, as an output value ("3440x1440"); empty when unknown.
inline std::string monitor_output_value() {
    int w = 0, h = 0;
    if (!platform::desktop_pixel_size(&w, &h) || w <= 0 || h <= 0) return {};
    char buf[32];
    std::snprintf(buf, sizeof buf, "%dx%d", w & ~1, h & ~1);
    return buf;
}

// A shape name for a size: "16:9", "21:9" (2.2 to 2.5), "32:9" (3.4 and up), "16:10", or "W:H" rounded.
inline std::string shape_of(int w, int h) {
    if (w <= 0 || h <= 0) return {};
    const double a = static_cast<double>(w) / h;
    if (a > 1.76 && a < 1.80) return "16:9";
    if (a > 1.58 && a < 1.62) return "16:10";
    if (a >= 2.2 && a < 2.5) return "21:9";
    if (a >= 3.4 && a < 3.7) return "32:9";
    char buf[24];
    std::snprintf(buf, sizeof buf, "%.2f:1", a);
    return buf;
}

}  // namespace nxrt::games::ObeliskChamber
