// SPDX-License-Identifier: GPL-3.0-or-later
// Fire Emblem: Fortune's Weave: the F1 menu (GamePlay::settings_menu, in place of the base settings page and the Diagnostics window).
// notes/menu.md has the design and how it was tested.
//
// One window over the game, tabs Display, Graphics, Frame rate, Audio, Controls, Game, Experimental (off-by-default features from
// runtime/docs/experimental.json) and Debug. F1 or Minus + Plus on the pad open
// and close it ([gfx] overlay_key, [gfx] overlay_pad); while it is open the game gets no input (play.cpp holds the keyboard, the mouse and
// the pad back). The mouse clicks and drags as usual; the pad navigates: the d-pad or the left stick moves, left / right change the value of
// the focused row, A opens a list or holds a slider, B goes back (and closes the menu when nothing is open), L / R switch tabs.
//
// Every change is applied at once and saved at once:
//   controls.ini (play mode's settings: window, vsync, frame limit, counter, audio, pad, HDR, picture) goes through UiHost::apply, which the
//   main thread applies at its next frame and writes back (play_config.cpp keeps the file's comments and unknown keys, nxrt::ini_merge);
//   ObeliskChamber.ini (the game's [fefw] [dlss] [media] ... keys) is written with nxrt::config_write, which changes the value in place and keeps the
//   rest of the file as it is.
// What the runtime can change while running is live. What is read once at start (the game picks its render config once, the upscaler and
// frame generation are set up once, the frame-rate hooks are installed at start) says "restart", and the row shows the value in force until
// then; nothing pretends to be live. A key set by an environment variable (NXRT_...) wins over the file: the row says so and is locked.
#include "ObeliskChamber_game.h"
#include "ObeliskChamber_framerate.h"
#include "ObeliskChamber_presets.h"

#include <algorithm>
#include <utility>
#include <atomic>
#include <chrono>
#include <array>
#include <cstdlib>
#include <cctype>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <map>
#include <string>
#include <vector>

#include "imgui.h"
#include "imgui_internal.h"   // NavMoveRequestCancel (left / right change a value), FocusItem, GetItemFlags
#include "extras/framegen.h"
#include "extras/framegen_ffx.h"
#include "extras/temporal.h"
#include "nxrt/audio_post.h"
#include "nxrt/audio_sink.h"
#include "nxrt/config.h"
#include "nxrt/cpu_info.h"
#include "nxrt/experimental.h"
#include "nxrt/extras.h"
#include "nxrt/nvn_backend.h"
#include "nxrt/frame_limiter.h"
#include "nxrt/gauge.h"
#include "nxrt/gfx.h"
#include "nxrt/input_source.h"
#include "nxrt/jc2_mouse.h"
#include "nxrt/kernel.h"
#include "nxrt/log.h"
#include "nxrt/lowlat.h"
#include "nxrt/overlay.h"
#include "nxrt/play.h"
#include "nxrt/menu_i18n.h"
#include "nxrt/haptic.h"
#include "nxrt/platform.h"
#include "nxrt/own_scene.h"
#include "nxrt/render_status.h"
#include "play_selftest.h"   // play::exit_process (Quit game)
#include "play_types.h"
#include "play_ui.h"

namespace nxrt::games::ObeliskChamber {

namespace {

constexpr const char* kTag = "menu";
namespace hid = nxrt::hid;
namespace haptic = nxrt::gfx::haptic;
using nxrt::gfx::tr;
using play::UiHost;

const ImVec4 kOrange(1.0f, 0.66f, 0.26f, 1.0f);
const ImVec4 kRestartTag(0.86f, 0.62f, 0.34f, 0.85f);
const ImVec4 kGreen(0.55f, 0.86f, 0.55f, 1.0f);
const ImVec4 kRed(1.0f, 0.42f, 0.38f, 1.0f);
const ImVec4 kAccent(0.42f, 0.78f, 0.96f, 1.0f);

enum Tab { kTabDisplay, kTabGraphics, kTabFrameRate, kTabAudio, kTabControls, kTabGame, kTabMods, kTabExperimental, kTabDebug, kTabCount };
constexpr const char* kTabNames[kTabCount] = {"Display", "Graphics", "Frame rate", "Audio", "Controls", "Game", "Mods", "Experimental", "Debug"};

// ---- the ObeliskChamber.ini keys the menu edits -------------------------------------------------------------------------------------------------
// The value read at start is kept (boot) so a restart-only row can show what is in force and the bottom bar can list what waits. A key the
// running game can take has a `live` function, called after the key is written (ini_put): the same paths Recomp Options uses.
enum class Norm { Text, Bool, Number };
struct IniKey {
    const char* sec;
    const char* key;
    const char* def;     // the default the runtime uses when the key is missing
    Norm norm;
    bool restart;        // read once at start
    const char* label;   // for the "waits for a restart" list
    void (*live)() = nullptr;   // applies the written value to the running game
};

// The live paths (ObeliskChamber_res.cpp, ObeliskChamber_play.cpp, the upscaler, the frame summary thread).
void live_scale() { res_live_apply(false); }        // render scale, fixed render size: a new size rebuilds by itself
void live_rebuild() { res_live_apply(true); }       // shadows, quality: the same size, so the rebuild is forced (two short pauses)
void live_rate() { play_set_rate(saved_gameplay_fps()); }
void live_smooth() {
    std::string v = config_get_str("fefw", "smooth_step", "auto");
    for (char& c : v) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    play_set_smooth(v == "1" || v == "on" || v == "true" ? 1 : v == "0" || v == "off" || v == "false" ? 0 : -1);
}
void live_frame_fixes() { frame_set_enabled(config_get_bool("fefw", "frame_fixes", true)); }
void live_dynres() { res_dynres_live(config_get_bool("nvn", "dynres", false)); }
void live_upscaler() { nxrt::nvn::backend_set_upscaler(config_get_str("dlss", "upscaler", "taau").c_str()); }
void live_shading_rate() { nvn::backend_set_shading_rate(config_get_str("nvn", "shading_rate", "off").c_str()); }
void live_model() { extras::set_dlss_preset_override(extras::dlss_preset_from_word(config_get_str("dlss", "preset"))); }
void live_tuning() {
    nxrt::nvn::backend_upscale_tuning(config_get_double("dlss", "history_weight", 12.0), config_get_double("dlss", "sharpness", 0.0));
}
void live_hitch() {   // the summary period is the thread's argument: start it again
    hitch_stop();
    hitch_start();
}

constexpr IniKey kIni[] = {
    {"gfx", "own_renderer", "0", Norm::Bool, true, "3D Renderer"},
    {"gfx", "own_glow_width", "console", Norm::Text, false, "glow", apply_glow},
    {"fefw", "output", "console", Norm::Text, true, "output size"},
    {"fefw", "ultrawide", "auto", Norm::Text, true, "ultrawide"},
    {"fefw", "ultrawide_hud", "centre", Norm::Text, true, "ultrawide HUD"},
    {"fefw", "render_ratio", "0", Norm::Number, false, "render scale", live_scale},
    {"fefw", "render", "", Norm::Text, false, "fixed render size", live_scale},
    {"fefw", "shadow_size", "0", Norm::Number, false, "shadow resolution", live_rebuild},
    {"fefw", "quality", "console", Norm::Text, false, "quality", live_rebuild},
    {"fefw", "reflections", "full", Norm::Text, true, "reflections"},
    {"fefw", "ambient_occlusion", "1", Norm::Bool, true, "ambient occlusion"},
    {"fefw", "crowd_detail", "full", Norm::Text, true, "crowd detail"},
    {"fefw", "scenery_detail", "full", Norm::Text, true, "scenery detail"},
    {"fefw", "npc_distance", "1", Norm::Number, true, "NPC limit"},
    {"fefw", "fps60", "0", Norm::Bool, false, "60 fps", live_rate},
    {"fefw", "fps120", "0", Norm::Bool, false, "120 fps", live_rate},
    {"fefw", "fps240", "0", Norm::Bool, false, "240 fps (testing, ini only)", live_rate},   // not offered in the menu: the rate combo clears it
    {"fefw", "smooth_step", "auto", Norm::Text, false, "smooth time step", live_smooth},
    {"fefw", "frame_fixes", "1", Norm::Bool, false, "frame-rate fixes", live_frame_fixes},
    {"fefw", "clock_log", "10", Norm::Number, false, "game clock log"},
    {"fefw", "camera_speed_pad", "1", Norm::Number, false, "camera speed (stick)", camera_live},
    {"fefw", "camera_speed_mouse", "1", Norm::Number, false, "camera speed (mouse)", camera_live},
    {"dlss", "upscaler", "taau", Norm::Text, false, "upscaler", live_upscaler},
    {"dlss", "preset", "default", Norm::Text, false, "DLSS model", live_model},
    {"nvn", "shading_rate", "off", Norm::Text, false, "scene shading rate", live_shading_rate},
    {"nvn", "dynres", "0", Norm::Bool, false, "dynamic resolution", live_dynres},
    {"nvn", "dynres_target", "0", Norm::Number, false, "dynamic resolution target"},
    {"nvn", "dynres_min", "0.7", Norm::Number, false, "dynamic resolution lowest scale"},
    {"nvn", "dynres_gain", "3", Norm::Number, false, "dynamic resolution least gain"},
    {"dlss", "frame_gen", "0", Norm::Text, true, "frame generation"},
    {"dlss", "sharpness", "0", Norm::Number, false, "FSR 3 sharpening", live_tuning},
    {"dlss", "history_weight", "12", Norm::Number, false, "TAAU history", live_tuning},
    {"media", "movies", "host", Norm::Text, true, "movies"},
    {"log", "level", "info", Norm::Text, false, "log level"},
    {"gfx", "log_fps", "0", Norm::Bool, false, "frame rate log"},          // vk_renderer.cpp reads it again every 128 frames
    {"play", "log_status", "0", Norm::Bool, false, "play status log"},     // play.cpp reads it again every two seconds
    {"input", "jc2_mouse", "auto", Norm::Text, false, "mouse controls"},
    {"diag", "hitch_summary_s", "10", Norm::Number, false, "frame summary log", live_hitch},
};

const IniKey* ini_key(const char* sec, const char* key) {
    for (const IniKey& k : kIni)
        if (!std::strcmp(k.sec, sec) && !std::strcmp(k.key, key)) return &k;
    return nullptr;
}

std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// The value as it compares: booleans and numbers by meaning, text case-insensitively.
std::string normalized(const IniKey& k, const std::string& v) {
    const std::string l = lower(v);
    switch (k.norm) {
        case Norm::Bool: return (l == "1" || l == "true" || l == "yes" || l == "on") ? "1" : "0";
        case Norm::Number: {
            char* end = nullptr;
            const double d = std::strtod(l.c_str(), &end);
            if (end == l.c_str() && !l.empty()) return l;   // a word: render_ratio = handheld is not 0
            char buf[32];
            std::snprintf(buf, sizeof buf, "%g", d);
            return buf;
        }
        default: return l;
    }
}

// ---- the menu's state (one per process; the presenting thread only) --------------------------------------------------------------------
struct Menu {
    play::Settings edit;          // the working copy of controls.ini's settings: resynced from the host whenever no widget is held
    play::Settings boot;          // in force since the start: what the restart-only rows compare against
    std::map<std::string, std::string> boot_ini;   // "sec.key" -> the value at start (kIni)
    int tab = kTabDisplay, tab_request = -1;
    bool focus_first = false;     // the first row of focus_tab takes the gamepad cursor (a tab switched by L / R)
    int focus_tab = -1;
    uint64_t opening = 0;
    bool preview = false;
    ImFont* picture_font = nullptr;
    int adjustment = 0;
    bool from_options = false;
    bool busy_last = false;       // a popup was open or a widget held at the end of the last frame (B / Escape belonged to it)
    std::string row_help;         // the current row's description
    std::string help;             // the focused or hovered row's description (bottom bar)
    std::string notice;
    bool notice_err = false;
    double notice_until = 0;
    std::vector<std::string> monitors;
    double monitors_at = -1e9;
    std::vector<std::pair<std::string, std::string>> audio_devices;   // (endpoint id, shown name)
    bool audio_loaded = false;
    // Experimental page: each feature as it was at start (restart notes), and the feature waiting for "Yes" on its first tick
    std::map<std::string, std::string> exp_boot;
    int exp_confirm = -1;
    bool exp_confirmed = false;   // "Yes" was pressed once since the game started: later ticks need no question
    // Debug page
    double phase_prev[kHpCount] = {}, phase_ms[kHpCount] = {};
    uint64_t frames_prev = 0;
    double sample_at = -1, frame_ms_avg = 0;
    // Debug page, CPU: sampled twice a second while the page is open
    cpu::Load cpu_load;
    std::vector<cpu::ThreadLoad> cpu_threads;
    double cpu_at = -1;
};

Menu& menu() {
    static Menu m;
    return m;
}

float px(float v) { return v * ImGui::GetFontSize() / 16.0f; }

void notify(Menu& m, const std::string& text, bool err = false) {
    m.notice = text;
    m.notice_err = err;
    m.notice_until = ImGui::GetTime() + (err ? 8.0 : 4.0);
}

std::string ini_now(const IniKey& k) { return config_get_str(k.sec, k.key, k.def); }
bool ini_env(const IniKey& k) { return std::strcmp(config_source(k.sec, k.key), "env") == 0; }
const std::string& ini_boot(Menu& m, const IniKey& k) {
    const std::string id = std::string(k.sec) + "." + k.key;
    auto it = m.boot_ini.find(id);
    if (it == m.boot_ini.end()) {
        // Recomp Options may already have changed the choice before F1 first opens.
        it = m.boot_ini.emplace(id, id == "gfx.own_renderer" ? (own::enabled() || own::start_problem() ? "1" : "0") : ini_now(k)).first;
    }
    return it->second;
}
bool ini_pending(Menu& m, const IniKey& k) {
    const bool restart = k.live == live_shading_rate ? !own::running() && !nvn::backend_shading_rate_ready() : k.restart;
    return restart && normalized(k, ini_now(k)) != normalized(k, ini_boot(m, k));
}

bool ini_put(Menu& m, const IniKey& k, const std::string& value, bool live = true) {
    ini_boot(m, k);   // the value in force is known before the first write
    std::string err;
    if (config_write(k.sec, k.key, value, &err)) {
        if (live && k.live) k.live();
        NXLOG_I(kTag, "[%s] %s = %s written to %s%s", k.sec, k.key, value.c_str(), config_file_path().c_str(),
                k.restart ? " (applies on restart)" : "");
        notify(m, std::string(tr("Saved")) + " [" + k.sec + "] " + k.key + " = " + value + (k.restart ? std::string("  ") + tr("(applies on restart)") : ""));
        return true;
    } else {
        NXLOG_W(kTag, "cannot write [%s] %s: %s", k.sec, k.key, err.c_str());
        notify(m, std::string(tr("Could not save")) + " [" + std::string(k.sec) + "] " + k.key + ": " + err, true);
        return false;
    }
}

void apply(UiHost& host, Menu& m) { host.apply(m.edit); }

// ---- widgets: a two-column table of rows, label left, the control right ----------------------------------------------------------------
enum class When { Live, Restart, Info };

// ImGui reads a key's state at io.KeysData[key - ImGuiKey_NamedKey_BEGIN] without a range check (asserts are off in this build), so
// ImGuiKey_None must never reach IsKeyPressed: it read 8 KiB before the ImGui context, and crashed when that page was not mapped.
bool pressed(ImGuiKey a, ImGuiKey b) { return ImGui::IsKeyPressed(a, true) || ImGui::IsKeyPressed(b, true); }

// Left / right on the focused, not held, row: -1 / +1, and the cursor stays where it is.
int step_dir() {
    if (!ImGui::IsItemFocused() || ImGui::IsItemActive()) return 0;
    int d = 0;
    if (pressed(ImGuiKey_GamepadDpadLeft, ImGuiKey_LeftArrow)) d = -1;
    else if (pressed(ImGuiKey_GamepadDpadRight, ImGuiKey_RightArrow)) d = 1;
    if (d) ImGui::NavMoveRequestCancel();
    return d;
}

// Called after each row's control.
void after_item(Menu& m) {
    // The first control of a tab switched to with L / R takes the gamepad cursor. FocusItem only moves the cursor there:
    // SetKeyboardFocusHere would also activate it, which turns a slider into a text box, and L / R wait while a control is
    // active, so the menu was stuck on that tab. A disabled first control is passed over. (fefw-recomp #169, metrist38)
    if (m.focus_first && m.tab == m.focus_tab && !(ImGui::GetItemFlags() & ImGuiItemFlags_Disabled)) {
        ImGui::FocusItem();
        ImGui::SetNavCursorVisible(true);   // A acts on the focused row only while the cursor shows
        m.focus_first = false;
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled) || ImGui::IsItemFocused()) m.help = m.row_help;
}

bool begin_rows(const char* id) {
    if (!ImGui::BeginTable(id, 2, ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_PadOuterX)) return false;
    ImGui::TableSetupColumn("##label", ImGuiTableColumnFlags_WidthStretch, 0.42f);
    ImGui::TableSetupColumn("##value", ImGuiTableColumnFlags_WidthStretch, 0.58f);
    return true;
}
void end_rows() { ImGui::EndTable(); }

void section(const char* title) {
    ImGui::Spacing();
    ImGui::PushStyleColor(ImGuiCol_Text, kAccent);
    ImGui::SeparatorText(tr(title));
    ImGui::PopStyleColor();
}

// Starts a row: the label (with a "restart" tag for what applies at the next start), then the control's cell, full width.
void row(Menu& m, const char* label, When when, const char* help) {
    ImGui::TableNextRow();
    ImGui::TableSetColumnIndex(0);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(tr(label));
    if (when == When::Restart) {
        ImGui::SameLine();
        ImGui::TextColored(kRestartTag, "%s", tr("restart"));
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", tr("Applies on restart: the game reads this once, when it starts."));
    }
    ImGui::TableSetColumnIndex(1);
    ImGui::SetNextItemWidth(-FLT_MIN);
    m.row_help = help ? help : "";
}

// Under a restart-only control: what runs until the restart.
void running_note(const char* label) {
    ImGui::TextColored(kOrange, tr("Applies on restart (running: %s)"), label);
}

void pending_note(bool pending, const std::string& running) {
    if (pending) running_note(running.empty() ? tr("default") : tr(running.c_str()));
}

// A value row that is set by an environment variable: shown, locked.
bool env_locked(const IniKey& k) {
    if (!ini_env(k)) return false;
    ImGui::TextDisabled(tr("%s (set by %s)"), ini_now(k).c_str(), config_env_name(k.sec, k.key).c_str());
    return true;
}

// A list. *idx may be -1 (a value no entry holds): `other` is shown then. Left / right step through the entries.
bool combo(Menu& m, const char* id, int* idx, const char* const* names, int n, const char* other = "Custom",
           bool other_is_text = false) {  // tr() at the sites
    bool changed = false;
    const char* preview = *idx >= 0 && *idx < n ? option_label(names, *idx) : other_is_text ? other : tr(other);
    if (ImGui::BeginCombo(id, preview, ImGuiComboFlags_HeightLarge)) {
        for (int i = 0; i < n; ++i) {
            const bool sel = i == *idx;
            if (ImGui::Selectable(option_label(names, i), sel) && !sel) {
                *idx = i;
                changed = true;
            }
            if (sel) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    after_item(m);
    if (const int d = step_dir()) {
        const int to = std::clamp((*idx < 0 ? 0 : *idx) + d, 0, n - 1);
        if (to != *idx) {
            *idx = to;
            changed = true;
        }
    }
    return changed;
}

bool check(Menu& m, const char* id, bool* v) {
    bool changed = ImGui::Checkbox(id, v);
    after_item(m);
    if (const int d = step_dir()) {
        const bool to = d > 0;
        if (to != *v) {
            *v = to;
            changed = true;
        }
    }
    return changed;
}

// For HDR luminance, zero means automatic. Step directly between zero and the first valid manual value.
double stepped(double value, int dir, double lo, double hi, double step, double minimum = 0) {
    const double next = std::clamp(std::round((value + dir * step) / step) * step, lo, hi);
    return minimum && next < minimum ? (dir < 0 ? 0 : minimum) : next;
}

// A slider; true when the value is to be applied (released after a drag, or stepped with left / right). *dragging: it moved this frame.
bool slider(Menu& m, const char* id, double* v, double lo, double hi, double step, const char* fmt, bool* dragging = nullptr,
            ImGuiSliderFlags flags = 0, double minimum = 0) {
    float f = static_cast<float>(*v);
    const bool moved = ImGui::SliderFloat(id, &f, static_cast<float>(lo), static_cast<float>(hi), fmt, flags | ImGuiSliderFlags_AlwaysClamp);
    after_item(m);
    if (moved) *v = f;
    bool commit = ImGui::IsItemDeactivatedAfterEdit();
    if (const int d = step_dir()) {
        const double to = stepped(*v, d, lo, hi, step, minimum);
        if (to != *v) {
            *v = to;
            commit = true;
        }
    }
    if (commit && minimum && *v > 0 && *v < minimum) *v = minimum;
    if (dragging) *dragging = moved;
    return commit;
}

bool islider(Menu& m, const char* id, int* v, int lo, int hi, int step, const char* fmt) {
    int x = *v;
    const bool moved = ImGui::SliderInt(id, &x, lo, hi, fmt, ImGuiSliderFlags_AlwaysClamp);
    after_item(m);
    if (moved) *v = x;
    bool commit = ImGui::IsItemDeactivatedAfterEdit();
    if (const int d = step_dir()) {
        const int to = std::clamp(*v + d * step, lo, hi);
        if (to != *v) {
            *v = to;
            commit = true;
        }
    }
    return commit;
}

// `help`: the help line of a button that is not in a row (row() sets it for the rest); without it the line would keep the text of
// the last row drawn before the button.
bool button(Menu& m, const char* label, const char* help = nullptr) {
    if (help) m.row_help = help;
    const bool b = ImGui::Button(tr(label));
    after_item(m);
    return b;
}

// A ObeliskChamber.ini list row: the entries' values in `vals`, the label of the running value when it is pending.
void ini_combo_row(Menu& m, const IniKey& k, const char* label, const char* help, const char* const* names, const char* const* vals, int n,
                   const char* other = "Custom (set in the ini)") {
    if (const char* reason = scene_setting_reason(k.key)) {
        row(m, label, When::Info, reason);
        ImGui::BeginDisabled();
        ImGui::TextWrapped("%s", tr(reason));
        ImGui::EndDisabled();
        return;
    }
    row(m, label, k.restart ? When::Restart : When::Live, help);
    if (env_locked(k)) return;
    const std::string now = normalized(k, ini_now(k));
    int idx = -1;
    for (int i = 0; i < n; ++i)
        if (normalized(k, vals[i]) == now) idx = i;
    ImGui::PushID(k.key);
    if (combo(m, "##v", &idx, names, n, other)) ini_put(m, k, vals[idx]);
    ImGui::PopID();
    if (k.restart && ini_pending(m, k)) {
        const std::string boot = normalized(k, ini_boot(m, k));
        if (names == kRendererNames && own::start_problem()) return running_note(option_label(names, 0));
        for (int i = 0; i < n; ++i)
            if (normalized(k, vals[i]) == boot) return running_note(option_label(names, i));
        pending_note(true, ini_boot(m, k));
    }
}

// ---- Display ----------------------------------------------------------------------------------------------------------------------------
constexpr const char* kWindowModeNames[] = {"Windowed", "Borderless fullscreen", "Exclusive fullscreen"};
constexpr const char* kWindowModeKeys[] = {"windowed", "borderless", "exclusive"};
constexpr int kSizes[][2] = {{1280, 720}, {1600, 900}, {1920, 1080}, {2560, 1440}, {3840, 2160}};
constexpr const char* kSizeNames[] = {"1280 x 720", "1600 x 900", "1920 x 1080", "2560 x 1440", "3840 x 2160"};
constexpr const char* kCornerNames[] = {"Top left", "Top right", "Bottom left", "Bottom right"};
constexpr const char* kDetailNames[] = {"Frame rate", "Frame rate and frame time", "Plus 1% low and the worst frame"};
constexpr const char* kScaleNames[] = {"Bilinear (plain)", "FSR 1 (AMD, sharpened)", "NIS (NVIDIA Image Scaling)"};
constexpr extras::UpscaleMode kScaleModes[] = {extras::UpscaleMode::Off, extras::UpscaleMode::Fsr1, extras::UpscaleMode::Nis};

void refresh_monitors(Menu& m) {
    const double now = ImGui::GetTime();
    if (now - m.monitors_at < 2.0) return;
    m.monitors_at = now;
    m.monitors.clear();
    const int n = platform::display_count();
    for (int i = 1; i <= n; ++i) {
        char buf[192];
        if (platform::display_name(i, buf, sizeof buf)) m.monitors.emplace_back(buf);
    }
}

// A ObeliskChamber.ini factor as a percent slider (1 = 100%). The value is written, and applied to the running game (ini_put calls the key's
// live function), when the slider is let go or stepped with left / right; while it is dragged only the slider moves, so a menu closed
// mid-drag leaves the game and the file agreeing.
void ini_percent_row(Menu& m, const IniKey& k, const char* id, const char* label, const char* help, int lo, int hi, int step) {
    row(m, label, When::Live, help);
    if (env_locked(k)) return;
    static std::map<std::string, int> held;   // the slider's value while it is dragged
    const std::string hid = id;
    auto it = held.find(hid);
    int pct = it != held.end() ? it->second : static_cast<int>(std::lround(std::atof(ini_now(k).c_str()) * 100.0));
    if (pct <= 0) pct = 100;
    pct = std::clamp(pct, lo, hi);
    const bool commit = islider(m, id, &pct, lo, hi, step, "%d%%");
    if (ImGui::IsItemActive() && !commit) held[hid] = pct;
    else held.erase(hid);
    if (commit) {
        char buf[32];
        std::snprintf(buf, sizeof buf, "%g", pct / 100.0);
        ini_put(m, k, buf);
    }
}

// Display > Camera: the camera's turn speed on top of the game's own Camera Speed settings (ObeliskChamber_camera.cpp).
void camera_group(Menu& m) {
    section("Camera");
    if (begin_rows("cam")) {
        const IniKey& kp = *ini_key("fefw", "camera_speed_pad");
        const IniKey& km = *ini_key("fefw", "camera_speed_mouse");
        ini_percent_row(m, kp, "##camp", "Camera speed (stick)",
                        "How fast the right stick turns the camera, on top of the game's own Camera Speed setting. 100% is the game's own.", 10, 300, 5);
        ini_percent_row(m, km, "##camm", "Camera speed (mouse)",
                        "How fast the mouse turns the camera, on top of the game's own Camera Speed (Mouse) setting. 100% is the game's own.", 10, 300, 5);
        end_rows();
    }
}

void display_page(UiHost& host, Menu& m, const play::LiveStatus& live) {
    play::DisplaySettings& d = m.edit.display;
    section("Window");
    if (begin_rows("win")) {
        row(m, "Window mode", When::Live, "Borderless fullscreen keeps the desktop resolution and switches at once; exclusive takes over the display. Alt+Enter flips windowed and fullscreen.");
        int mode = 0;
        for (int i = 0; i < 3; ++i)
            if (d.window_mode == kWindowModeKeys[i]) mode = i;
        if (combo(m, "##wm", &mode, kWindowModeNames, 3)) {
            d.window_mode = kWindowModeKeys[mode];
            apply(host, m);
        }

        refresh_monitors(m);
        row(m, "Monitor", When::Live, "The display the window moves to; the fullscreen modes use it.");
        {
            std::vector<const char*> names = {"Automatic (where the window is)"};
            for (const std::string& s : m.monitors) names.push_back(s.c_str());
            int idx = d.monitor <= static_cast<int>(m.monitors.size()) ? d.monitor : -1;
            if (combo(m, "##mon", &idx, names.data(), static_cast<int>(names.size()), "Not connected")) {
                d.monitor = idx;
                apply(host, m);
            }
        }

        row(m, "Window size", When::Live, "The client size in windowed mode. It changes at once while windowed; in fullscreen it is the size the window goes back to.");
        int sz = -1;
        for (int i = 0; i < 5; ++i)
            if (kSizes[i][0] == d.width && kSizes[i][1] == d.height) sz = i;
        char custom[48];
        std::snprintf(custom, sizeof custom, "%d x %d", d.width, d.height);
        if (combo(m, "##ws", &sz, kSizeNames, 5, custom)) {
            d.width = kSizes[sz][0];
            d.height = kSizes[sz][1];
            apply(host, m);
        }

        row(m, "Keep aspect ratio", When::Live, "On keeps the output's shape, adding black bars where needed. Off stretches the picture to fill the window.");
        if (check(m, "##ka", &d.keep_aspect)) apply(host, m);
        end_rows();
    }
    ImGui::TextDisabled(tr("Now: %s, %d x %d, %.2f Hz display, present mode %s"), live.window_mode, live.width, live.height,
                        static_cast<double>(live.refresh_hz), live.present_mode);

    section("Scaling to the window");
    if (begin_rows("scale")) {
        extras::UpscaleSettings& u = m.edit.extras.upscale;
        row(m, "Filter", When::Live,
            "How the game's output (Graphics > Output size) is scaled to the window when they differ. FSR 1 and NIS sharpen while they enlarge; "
            "a smaller window is always averaged.");
        int idx = -1;
        for (int i = 0; i < 3; ++i)
            if (u.mode == kScaleModes[i]) idx = i;
        if (combo(m, "##flt", &idx, kScaleNames, 3, "Other (set in controls.ini)")) {
            u.mode = kScaleModes[idx];
            apply(host, m);
        }
        if (idx < 0 && u.mode != extras::UpscaleMode::Off)   // fsr3, dlss, dlaa or xess written by hand: the game's own upscaler does that job
            ImGui::TextColored(kOrange, "%s", tr("The temporal mode in controls.ini is not used here: the game upscales its own scene (Upscaler, below)."));
        if (u.mode == extras::UpscaleMode::Fsr1 || u.mode == extras::UpscaleMode::Nis) {
            row(m, "Sharpness", When::Live, "1 is the sharpest.");
            if (slider(m, "##shp", &u.sharpness, 0.0, 1.0, 0.05, "%.2f")) apply(host, m);
        }
        end_rows();
    }

    camera_group(m);

    section("Frame rate counter");
    if (begin_rows("fps")) {
        play::FpsSettings& f = m.edit.fps;
        row(m, "Show the counter", When::Live, "A small frame rate counter in a corner. The hotkey flips it in the game.");
        if (check(m, "##show", &f.show)) apply(host, m);
        row(m, "Corner", When::Live, nullptr);
        int corner = static_cast<int>(f.corner);
        if (combo(m, "##corner", &corner, kCornerNames, 4)) {
            f.corner = static_cast<play::Corner>(corner);
            apply(host, m);
        }
        row(m, "Detail", When::Live, nullptr);
        int detail = std::clamp(f.detail, 0, 2);
        if (combo(m, "##detail", &detail, kDetailNames, 3)) {
            f.detail = detail;
            apply(host, m);
        }
        row(m, "Also in screenshots", When::Live, "Screenshots leave the counter out unless this is on.");
        if (check(m, "##shots", &f.in_screenshots)) apply(host, m);
        row(m, "Hotkey", When::Info, "[fps] key in controls.ini.");
        const std::string key = play::input_name(f.key);
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(key.empty() ? tr("none") : key.c_str());
        end_rows();
    }
    section("Screenshots");
    if (begin_rows("shot")) {
        play::ScreenshotSettings& sh = m.edit.shot;
        bool on = sh.key.kind == play::InKind::Key;
        row(m, "Screenshot key", When::Live, "Saves a picture in the screenshots folder next to the game. Steam's overlay also uses F12.");
        if (check(m, "##shot_on", &on)) {
            sh.key = on ? play::InputId{play::InKind::Key, play::kScancodeF12} : play::InputId{};
            apply(host, m);
        }
        row(m, "Key", When::Info, "[screenshot] key in controls.ini.");
        const std::string key = on ? play::input_name(sh.key) : std::string();
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(key.empty() ? tr("none") : key.c_str());
        end_rows();
    }
}

// ---- Graphics ---------------------------------------------------------------------------------------------------------------------------
// The output list (ObeliskChamber_presets.h kOutputChoices) named by shape, then "This monitor" (the display the window is on) when its
// size is known. Rebuilt when the menu draws, so a window moved to another display shows that one.
struct OutputList {
    std::vector<std::string> names, vals;
    std::vector<const char*> name_ptrs;
    int monitor = -1;    // the index of the "This monitor" entry, -1 when there is none
};
std::string output_choice_name(const OutputChoice& o) {
    std::string n;
    if (!std::strcmp(o.shape, "16:9")) n = "16:9  ";
    else if (!std::strcmp(o.shape, "21:9")) n = std::string(tr("21:9 ultrawide")) + "  ";
    else if (!std::strcmp(o.shape, "32:9")) n = std::string(tr("32:9 super ultrawide")) + "  ";
    n += tr(o.size);
    if (*o.note) n += std::string(" (") + tr(o.note) + ")";
    return n;
}
const OutputList& output_list() {
    static OutputList l;
    static std::string monitor_was = "?";
    const std::string mon = monitor_output_value();
    if (mon == monitor_was && !l.vals.empty()) return l;
    monitor_was = mon;
    l = OutputList{};
    for (const OutputChoice& o : kOutputChoices) l.names.push_back(output_choice_name(o)), l.vals.emplace_back(o.value);
    if (!mon.empty()) {
        int w = 0, h = 0;
        std::sscanf(mon.c_str(), "%dx%d", &w, &h);
        l.monitor = static_cast<int>(l.vals.size());
        l.names.push_back(std::string(tr("This monitor")) + ": " + std::to_string(w) + " x " + std::to_string(h) + " (" + shape_of(w, h) + ")");
        l.vals.push_back(mon);
    }
    for (const std::string& n : l.names) l.name_ptrs.push_back(n.c_str());
    return l;
}
constexpr const char* kWideNames[] = {"Auto (outputs wider than 16:9)", "Off (16:9, stretched)"};
constexpr const char* kWideVals[] = {"auto", "off"};
constexpr const char* kHudNames[] = {"Centre (with the menus)", "Edges of the screen", "Edges of a 21:9 area"};
constexpr const char* kHudVals[] = {"centre", "edges", "21:9"};
constexpr const char* kRatioNames[] = {"Game default (half per side)", "33% (ultra performance)", "50% (performance)", "59% (balanced)",
                                       "67% (quality)", "75%", "85%", "98% (near native)", "100% (native: anti-aliasing only)",
                                       "Handheld (540p, at least half per side)"};
constexpr const char* kRatioVals[] = {"0", "0.33", "0.5", "0.59", "0.67", "0.75", "0.85", "0.98", "1.0", "handheld"};
constexpr const char* kShadowNames[] = {"Game default (2048 docked)", "1024", "1536", "2048", "3072", "4096", "6144", "8192"};
constexpr const char* kShadowVals[] = {"0", "1024", "1536", "2048", "3072", "4096", "6144", "8192"};
constexpr const char* kQualityNames[] = {"Console (handheld configs keep their cuts)", "Docked quality in every config",
                                         "Handheld quality in every config (lighter)"};
constexpr const char* kQualityVals[] = {"console", "docked", "handheld"};
constexpr const char* kUpscalerNames[] = {"TAAU (built in, temporal)", "DLSS (NVIDIA RTX, through Streamline)",
                                          NXRT_VENDOR_UPSCALERS ? "FSR 3 (AMD FidelityFX)" : "FSR 4 (AMD, fsr4-vk library; applies at the next start)",
                                          "XeSS (Intel, any GPU with DP4a)", "Bilinear (no anti-aliasing)", "Auto (DLSS, else XeSS, else FSR 3, else TAAU)"};
constexpr const char* kUpscalerVals[] = {"taau", "dlss", "fsr3", "xess", "bilinear", "auto"};
// The upscalers this build can run (kUpscalerVals order, same ini words): all of them when the vendor upscalers are built (NXRT_VENDOR_UPSCALERS),
// else TAAU and Bilinear only. DLSS, FSR 3 and XeSS are not offered then, and neither is Auto, which only picks one of them. A vendor word
// that is already in the ini shows as "Custom" and runs as TAAU (extras::upscaler_word_for_build).
struct UpscalerList {
    const char* names[6];
    const char* vals[6];
    int n = 0;
};
const UpscalerList& upscaler_list() {
    static const UpscalerList list = [] {
        UpscalerList l;
        for (int i = 0; i < 6; ++i)
            if (extras::vendor_upscalers_built() || i == 0 || i == 4 || (i == 2 && extras::ffx_upscaler_built())) {      // 0 taau, 2 fsr3 / FSR 4, 4 bilinear
                l.names[l.n] = kUpscalerNames[i];
                l.vals[l.n++] = kUpscalerVals[i];
            }
        return l;
    }();
    return list;
}
constexpr const char* kFgNames[] = {"Off", "DLSS Frame Generation (RTX 40 or newer)", "FSR 3 frame generation"};
constexpr const char* kFgVals[] = {"0", "dlss", "fsr3"};
constexpr const char* kHdrModeNames[] = {"Off", "On", "Auto"};
constexpr const char* kHdrFormatNames[] = {"Auto", "HDR10", "scRGB"};

// The output size an [fefw] output value means (0 x 0: the config's own), as ObeliskChamber_res.cpp works it out: a window is fitted to 16:9 unless
// it is wider and ultrawide is on; with ultrawide on a narrower size gets 16:9 inside it.
void output_size(const std::string& v, bool wide, int* w, int* h) {
    *w = *h = 0;
    const std::string o = lower(v);
    if (o == "720p") *w = 1280, *h = 720;
    else if (o == "1080p") *w = 1920, *h = 1080;
    else if (o == "1440p") *w = 2560, *h = 1440;
    else if (o == "2160p" || o == "4k") *w = 3840, *h = 2160;
    else if (o == "window") {
        platform::pixel_size(w, h);
        if (*w > 0 && *h > 0 && !(wide && wide_aspect(*w, *h))) {
            const int fw = std::min(*w, *h * 16 / 9);
            *w = fw & ~1;
            *h = (fw * 9 / 16) & ~1;
        }
    } else if (o == "screen") {
        platform::desktop_pixel_size(w, h);
        if (*w > 0 && *h > 0) {
            if (!(wide && wide_aspect(*w, *h))) *w = std::min(*w, *h * 16 / 9), *h = *w * 9 / 16;
            *w &= ~3, *h &= ~3;
        }
    } else std::sscanf(o.c_str(), "%dx%d", w, h);
    if (wide && *w > 0 && *h > 0 && static_cast<double>(*w) * 9.0 * 1.01 < static_cast<double>(*h) * 16.0) *h = (*w * 9 / 16) & ~1;
    if (wide && wide_aspect(*w, *h) && (*w > 3840 || *h > 2160)) {   // the shape within the 3840x2160 window textures
        const double s = std::min(3840.0 / *w, 2160.0 / *h);
        *w = 2 * static_cast<int>(std::lround(*w * s / 2));
        *h = 2 * static_cast<int>(std::lround(*h * s / 2));
    }
}

// A preset changes three live settings and four detail settings read at startup.
void preset_row(Menu& m) {
    const IniKey* keys[7];
    for (int i = 0; i < 7; ++i) keys[i] = ini_key("fefw", kPresetKeys[i]);
    row(m, "Graphics preset", When::Live,
        "Sets render scale, shadows and quality now. Restart for reflections, ambient occlusion, crowd and "
        "scenery detail. Output size and upscaler stay unchanged.");
    for (const IniKey* k : keys)
        if (env_locked(*k)) return;
    static const char* names[kGraphicsPresetCount];
    for (int i = 0; i < kGraphicsPresetCount; ++i) names[i] = kGraphicsPresets[i].name;
    int idx = graphics_preset_current();
    if (combo(m, "##preset", &idx, names, kGraphicsPresetCount, "Custom")) {
        const GraphicsPreset& p = kGraphicsPresets[idx];
        const int saved = save_graphics_preset(p, [&](int i, const char* value) { return ini_put(m, *keys[i], value, false); });
        if (saved) live_rebuild();
        if (saved < 7) {
            char message[256];
            std::snprintf(message, sizeof message, saved ? tr("Preset partly saved. Could not save %s.") : tr("Preset not saved. Could not save %s."),
                          tr(keys[saved]->label));
            notify(m, message, true);
            return;
        }
        NXLOG_I(kTag, "graphics preset %s: render_ratio %s, shadow_size %s, quality %s, reflections %s, ambient_occlusion %s, crowd_detail %s, scenery_detail %s", p.name,
                p.render_ratio, p.shadow_size, p.quality, p.reflections, p.ambient_occlusion, p.crowd_detail, p.scenery_detail);
        notify(m, std::string(tr("Graphics preset")) + ": " + tr(p.name));
    }
}

// Under the Ultrawide row: a wide output with Ultrawide off is stretched; a 16:9 output on a wide monitor is pillarboxed. Says which.
void wide_notes() {
    int ow = 0, oh = 0;
    const bool wide_on = lower(ini_now(*ini_key("fefw", "ultrawide"))) != "off";
    if (!wide_on && lower(ini_now(*ini_key("fefw", "output"))) == "screen") return;   // fitted to 16:9 then, not stretched
    output_size(ini_now(*ini_key("fefw", "output")), true, &ow, &oh);   // true: the shape as asked for
    const bool out_wide = ow > 0 && oh > 0 && wide_aspect(ow, oh);
    int mw = 0, mh = 0;
    const bool mon_wide = platform::desktop_pixel_size(&mw, &mh) && wide_aspect(mw, mh);
    std::string note;
    if (out_wide && !wide_on) {
        note = tr("This output is wider than 16:9 but Ultrawide is Off: the 16:9 picture is stretched. Set Ultrawide to Auto.");
    } else if (!out_wide && mon_wide) {
        char buf[256];
        const std::string shape = shape_of(mw, mh);
        std::snprintf(buf, sizeof buf, tr("This monitor is %d x %d (%s). For a wide picture pick This monitor or a %s size as Output size."), mw, mh,
                      shape.c_str(), shape.c_str());
        note = buf;
    }
    if (note.empty()) return;
    ImGui::TableNextRow();
    ImGui::TableSetColumnIndex(1);
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextColored(kOrange, "%s", note.c_str());
    ImGui::PopTextWrapPos();
}

void resolution_group(Menu& m) {
    section("Resolution");
    ImGui::TextWrapped("%s", tr("Presets change render scale, shadows and quality at once. Restart for 3D Renderer, output size, Ultrawide, "
                                "reflections, ambient occlusion, crowd and scenery detail."));
    if (begin_rows("res")) {
        ini_combo_row(m, *ini_key("gfx", "own_renderer"), "3D Renderer",
                      "{renderer} is experimental. Mods that change the game's 3D shaders or drawing may have no effect with it. Restart to switch. Menus and movies stay the same.",
                      kRendererNames, kRendererVals, 2);
        if (const char* note = scene_view_note(); note && !own::start_problem()) ImGui::TextWrapped("%s", tr(note));
        ini_combo_row(m, *ini_key("gfx", "own_glow_width"), "Glow",
                      "Wide keeps the console look. Narrow uses the picture's pixels, so glows shrink at higher resolutions.",
                      kGlowNames, kGlowVals, 2);
        preset_row(m);
        // the output: the entries, or a WxH from the ini shown as it is
        const IniKey& out = *ini_key("fefw", "output");
        {
            const std::string v = lower(ini_now(out));
            const char* cur = v == "4k" ? "2160p" : v.c_str();
            row(m, "Output size", When::Restart,
                "Sets the resolution of the game image, menus and effects. Screen Resolution follows the starting display. For "
                "wide screens use Ultrawide Auto and borderless fullscreen. Larger sizes scale down to fit 3840 x 2160.");
            if (!env_locked(out)) {
                const OutputList& ol = output_list();
                const int n = static_cast<int>(ol.vals.size());
                int idx = -1;
                for (int i = 0; i < n && idx < 0; ++i)
                    if (cur == ol.vals[static_cast<size_t>(i)]) idx = i;
                const std::string other = std::string(tr("Custom")) + ": " + ini_now(out);
                if (combo(m, "##out", &idx, ol.name_ptrs.data(), n, other.c_str(), true)) ini_put(m, out, ol.vals[static_cast<size_t>(idx)]);
                pending_note(ini_pending(m, out), ini_boot(m, out));
            }
        }
        ini_combo_row(m, *ini_key("fefw", "ultrawide"), "Ultrawide",
                      "Auto widens the 3D view on outputs wider than 16:9 and keeps menus, text and movies centred. Narrower outputs "
                      "get black bars. Off stretches the 16:9 picture across a wide screen.",
                      kWideNames, kWideVals, 2);
        wide_notes();
        ini_combo_row(m, *ini_key("fefw", "ultrawide_hud"), "Ultrawide HUD",
                      "On wide screens, keep the HUD in the centre 16:9 area or move maps, gauges and button guides to the edges of "
                      "the screen or a 21:9 area. Menus and dialogue stay centred.",
                      kHudNames, kHudVals, 3);
        ini_combo_row(m, *ini_key("fefw", "render_ratio"), "Render scale",
                      "The 3D render size per side as a share of the output; the game's upscaler (Graphics > Upscaler) fills the rest. "
                      "100% renders at the output size and only anti-aliases; 98% looks nearly the same and was a little faster at 4K with DLSS.",
                      kRatioNames, kRatioVals, static_cast<int>(std::size(kRatioVals)));
        {
            ini_combo_row(m, *ini_key("nvn", "dynres"), "Dynamic resolution",
                          "Adjusts 3D resolution in 10% steps to reach the target frame rate. Keeps a lower scale only if it helps "
                          "enough. Menus and output size stay unchanged. Requires an output size other than Console.",
                          std::array<const char*, 2>{"Off", "On"}.data(), std::array<const char*, 2>{"0", "1"}.data(), 2);
            if (res_rebuild_steps())
                ImGui::TextWrapped("%s", own::running() ? tr("With {renderer} each step rebuilds the render targets, which can cause a short pause.")
                                                        : tr("Each step rebuilds the render targets, which can cause a short pause."));
            const IniKey& tk = *ini_key("nvn", "dynres_target");
            const IniKey& mk = *ini_key("nvn", "dynres_min");
            const IniKey& gk = *ini_key("nvn", "dynres_gain");
            const int pct = nxrt::nvn::backend_dynres_scale_percent();
            const std::string now_note = pct > 0 ? std::string(tr("Dynamic resolution is running. Requested scale")) + ": " + std::to_string(pct) + "%. "
                                                 : std::string(tr("Dynamic resolution is not running (turn it on above; it needs an Output size other than Console).")) + " ";
            row(m, "  Target frame rate", When::Live,
                (now_note + tr("The target follows the gameplay rate and frame limit when either is lower. A higher saved target returns when the rate rises. Paused keeps full size.")).c_str());
            if (!env_locked(tk)) {
                int idx = dynamic_target_index();
                if (combo(m, "##dynres_target", &idx, kTargetNames, dynamic_target_count(), "Custom (set in the ini)")) ini_put(m, tk, kTargetVals[idx]);
            }
            ini_combo_row(m, mk, "  Lowest scale", "Dynamic resolution never goes under this share of the render size (per side).",
                          std::array<const char*, 7>{"50%", "60%", "67%", "70%", "75%", "80%", "85%"}.data(),
                          std::array<const char*, 7>{"0.5", "0.6", "0.67", "0.7", "0.75", "0.8", "0.85"}.data(), 7);
            ini_combo_row(m, gk, "  Least gain per step",
                          "What a 10% step down has to add to the frame rate to be kept. Higher protects the picture more; lower chases "
                          "the target harder.",
                          std::array<const char*, 5>{"Off (keep every step)", "1%", "2%", "3%", "5%"}.data(), std::array<const char*, 5>{"0", "1", "2", "3", "5"}.data(), 5);
            auto num = [&](const IniKey& k, double off) { return ini_env(k) ? off : std::atof(ini_now(k).c_str()); };
            nxrt::nvn::backend_dynres_set(num(tk, -1.0), num(mk, 0.0), num(gk, -1.0));
        }
        const IniKey& fixed = *ini_key("fefw", "render");
        if (!ini_now(fixed).empty() || ini_pending(m, fixed)) {
            row(m, "Fixed render size", When::Live, "[fefw] render = WxH wins over the render scale. Clear it to use the scale.");
            if (!env_locked(fixed)) {
                ImGui::AlignTextToFramePadding();
                ImGui::TextUnformatted(ini_now(fixed).empty() ? tr("(cleared)") : ini_now(fixed).c_str());
                if (!ini_now(fixed).empty()) {
                    ImGui::SameLine();
                    if (button(m, "Clear##render")) ini_put(m, fixed, "");
                }
                pending_note(ini_pending(m, fixed), ini_boot(m, fixed));
            }
        }
        ini_combo_row(m, *ini_key("fefw", "shadow_size"), "Shadow resolution", "The shadow map's base size. Larger is sharper and costs GPU time and memory (8192: about 1.3 GB more).",
                      kShadowNames, kShadowVals, 8);
        ini_combo_row(m, *ini_key("fefw", "quality"), "Quality",
                      "Docked gives every render configuration the docked one's shadows and effects, so a handheld or 1080p answer keeps them.",
                      kQualityNames, kQualityVals, 3);
        // the game's own graphics data, edited as it loads (ObeliskChamber_detail.cpp)
        constexpr const char* kReflNames[] = {"Full", "Reduced (8 steps per ray)", "Off"};
        constexpr const char* kReflVals[] = {"full", "reduced", "off"};
        ini_combo_row(m, *ini_key("fefw", "reflections"), "Reflections",
                      "Both scene renderers show nearby reflections in water from 1.2.0. Reduced limits each ray to 8 steps. Applies on restart.", kReflNames, kReflVals, 3);
        constexpr const char* kOnOff[] = {"On", "Off"};
        constexpr const char* kOnOffVals[] = {"1", "0"};
        ini_combo_row(m, *ini_key("fefw", "ambient_occlusion"), "Ambient occlusion",
                      "The soft shading in corners. Off saves GPU time everywhere, with flatter lighting.", kOnOff, kOnOffVals, 2);
        constexpr const char* kDetailNames[] = {"Full", "Reduced"};
        constexpr const char* kDetailVals[] = {"full", "reduced"};
        ini_combo_row(m, *ini_key("fefw", "crowd_detail"), "Crowd detail",
                      "Reduced: crowd characters switch to their simpler models twice as soon, for busy towns and battles.", kDetailNames, kDetailVals, 2);
        ini_combo_row(m, *ini_key("fefw", "scenery_detail"), "Scenery detail",
                      "Reduced: scenery switches to its simpler versions at 60% of the distance (50 m becomes 30 m).", kDetailNames, kDetailVals, 2);
        // [fefw] npc_distance (ObeliskChamber_crowd.cpp): the hub crowd's model limit, display distance and draw budget
        constexpr const char* kNpcNames[] = {"0.5x (fewer, faster)", "0.75x (fewer)", "Console (the game's own)", "1.5x", "2x", "3x", "4x"};
        constexpr const char* kNpcVals[] = {"0.5", "0.75", "1", "1.5", "2", "3", "4"};
        ini_combo_row(m, *ini_key("fefw", "npc_distance"), "NPC limit",
                      "Scales the number of townspeople, their visibility distance and the drawing budget. Higher values reduce "
                      "sudden appearances but use more memory and CPU time. Console keeps the original limits.",
                      kNpcNames, kNpcVals, 7);
        end_rows();
    }
    const RenderSize next = res_preview(res_rt_pool_extended());
    if (next.output_w > 0) {
        ImGui::TextDisabled(tr("Next start: %d x %d rendered into %d x %d%s%s"), next.render_w, next.render_h, next.output_w, next.output_h,
                            next.capped ? tr(" (render-target pool limit)") : "",
                            wide_aspect(next.output_w, next.output_h) && lower(ini_now(*ini_key("fefw", "ultrawide"))) != "off" ? tr(", ultrawide") : "");
    } else if (next.render_w > 0) {
        ImGui::TextDisabled(tr("Fixed render size: %d x %d. Console output is 16:9."), next.render_w, next.render_h);
    }
    if (next.mismatch && config_get_bool("gfx", "own_renderer", false) && !own::refused_for_good()) {
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextColored(kOrange, "%s", tr("These aspect ratios differ by over 2%. Game will draw this scene instead of {renderer}."));
        const IniKey& fixed = *ini_key("fefw", "render");
        if (!ini_now(fixed).empty())
            ImGui::TextWrapped("%s", ini_env(fixed) ? tr("Remove NXRT_FEFW_RENDER and restart to use Render scale.")
                                                   : tr("Choose Clear beside Fixed render size ([fefw] render) to use Render scale."));
        ImGui::PopTextWrapPos();
    }
    const WideInfo wi = wide_info();
    if (wi.active)
        ImGui::TextDisabled(tr("Ultrawide now: %d x %d, %.2fx a 16:9 picture's width; UI in the centred %d x %d"), wi.out_w, wi.out_h,
                            static_cast<double>(wi.k), static_cast<int>(std::lround(wi.out_h * 16.0 / 9.0)), wi.out_h);
}

const char* picture_name(render_status::Picture p) {
    switch (p) {
        case render_status::Picture::Native: return "{renderer} renderer";
        case render_status::Picture::Split: return "Split ({renderer} half)";
        case render_status::Picture::None: return "No scene";
        default: return "Game renderer";
    }
}

void upscaler_group(Menu& m, const render_status::Snapshot& s) {
    section("Upscaler and frame generation");
    if (begin_rows("ups")) {
        const IniKey& up = *ini_key("dlss", "upscaler");
        ini_combo_row(m, up, "Upscaler",
                      !extras::vendor_upscalers_built()
                          ? "TAAU is built in. FSR 4 needs the fsr4-vk library (amd_fidelityfx_upscaler_vk.so in upscalers/fsr) and a restart. "
                            "If it is unavailable, TAAU takes over. DLSS and XeSS are not in this build."
                          : "TAAU is built in. DLSS needs an RTX GPU. DLSS, FSR 3 and XeSS need their DLLs. If an upscaler is unavailable, "
                            "TAAU takes over. Restart to enable DLSS or XeSS if it was not ready at launch.",
                      upscaler_list().names, upscaler_list().vals, upscaler_list().n);
        std::string u = lower(ini_now(up));
        if (!extras::vendor_upscalers_built() && (u == "fsr" || (extras::kFsr4Word && u == "fsr4"))) u = "fsr3";
        if (!ini_env(up) && !nxrt::nvn::backend_upscaler_ready(u.c_str()))
            ImGui::TextColored(kOrange, "%s", tr("This upscaler was not set up when the game started: TAAU runs until the next start."));
        if (extras::vendor_upscalers_built() && (u == "dlss" || u == "auto")) {
            IniKey pk = *ini_key("dlss", "preset");
            pk.def = extras::dlss_preset_word(extras::dlss_preset());
            ini_combo_row(m, pk, "DLSS model",
                          "K, J, L and M favour image quality. E and F use less GPU time. Default may select E on RTX 20 and 30 cards. If "
                          "a model is missing, DLSS uses its default. Changes apply immediately.",
                          std::array<const char*, 7>{"Default", "K (transformer)", "J (transformer)", "L (transformer, 2nd generation)",
                                                     "M (transformer, 2nd generation, faster)", "E (older model, lightest)", "F (older model)"}.data(),
                          std::array<const char*, 7>{"default", "k", "j", "l", "m", "e", "f"}.data(), 7);
            const int model = extras::temporal_dlss_effective_preset();
            const char* source = "controls.ini";
            if (model && !extras::dlss_preset())
                source = "[upscale] dlss_preset_auto";
            else if (config_has(pk.sec, pk.key) && extras::dlss_preset_from_word(lower(ini_now(pk))) >= 0)
                source = ini_env(pk) ? "NXRT_DLSS_PRESET" : "[dlss] preset";
            else if (config_has("upscale", "dlss_preset"))
                source = !std::strcmp(config_source("upscale", "dlss_preset"), "env") ? "NXRT_UPSCALE_DLSS_PRESET" : "[upscale] dlss_preset";
            const char letter[] = {static_cast<char>('A' + model - 1), 0};
            ImGui::TextDisabled(tr("DLSS request: %s (%s)"), model ? letter : tr("library default"), source);
        }
        {
            IniKey sk = *ini_key("nvn", "shading_rate");
            sk.restart = !own::running() && !nvn::backend_shading_rate_ready();
            ini_combo_row(m, sk, "Scene shading rate", scene_rate_help(),
                          std::array<const char*, 4>{"Off (every pixel)", "2x1 (half, horizontal)", "2x2 (quarter)", "1x2 (half, vertical)"}.data(),
                          kRateVals, scene_rate_count(), lower(ini_now(sk)) == "scene:1x2" ? "Off (1x2 unavailable)" : "Custom rules (set in the ini)");
        }
        if (extras::ffx_upscaler_built() && u == "fsr3")
            ini_combo_row(m, *ini_key("dlss", "sharpness"), "FSR 3 sharpening", nullptr,
                          std::array<const char*, 5>{"Off", "0.25", "0.5", "0.75", "1 (sharpest)"}.data(),
                          std::array<const char*, 5>{"0", "0.25", "0.5", "0.75", "1"}.data(), 5);
        if (u == "taau" || u.empty())
            ini_combo_row(m, *ini_key("dlss", "history_weight"), "TAAU history",
                          "How much of the history TAAU keeps: higher is smoother and slower to follow change.",
                          std::array<const char*, 5>{"6 (sharper in motion)", "8", "12 (default)", "16", "24 (smoother)"}.data(),
                          std::array<const char*, 5>{"6", "8", "12", "16", "24"}.data(), 5);
        const IniKey& fg = *ini_key("dlss", "frame_gen");
        if (extras::vendor_upscalers_built()) {      // DLSS-G and FSR 3 frame generation exist only with the vendor upscalers
            row(m, "Frame generation", When::Restart,
                "Adds one frame per rendered frame. Keep vsync and low latency off. DLSS-G needs RTX 40 or newer, Streamline "
                "and hardware GPU scheduling. FSR 3 needs amd_fidelityfx_vk.dll v1.1.4.");
            if (!env_locked(fg)) {
                std::string v = lower(ini_now(fg));
                if (v == "1") v = "dlss";
                if (v == "3") v = "fsr3";
                int idx = -1;
                for (int i = 0; i < 3; ++i)
                    if (v == kFgVals[i]) idx = i;
                if (combo(m, "##fg", &idx, kFgNames, 3, (std::string(tr("Other")) + ": " + ini_now(fg)).c_str())) ini_put(m, fg, kFgVals[idx]);
                pending_note(ini_pending(m, fg), ini_boot(m, fg));
            }
        }
        end_rows();
    }
    const char* in_use = !s.seen ? tr("no new upscaling")
                         : s.actual == render_status::Backend::Unknown ? tr("no upscaler")
                                                                       : tr(render_status::backend_name(s.actual));
    ImGui::TextDisabled(tr("Running: %s, %s. Frame generation %s."), tr(picture_name(s.picture)), in_use,
                        extras::framegen_vsync_paused() ? tr("paused: vsync is on and the display is under twice the game's frame rate")
                        : extras::framegen_running()    ? tr("on")
                        : extras::framegen_requested()  ? tr("asked for, not running (see the log)")
                                                        : tr("off"));
    // "found" only when every file the feature needs is there (the log names a missing one)
    if (extras::vendor_upscalers_built())
        ImGui::TextDisabled(tr("Files found: DLSS %s, DLSS-G %s, FSR 3 upscaling %s, FSR 3 frame generation %s, XeSS %s."),
                            extras::temporal_dlss_available() ? tr("yes") : tr("no"), extras::streamline_framegen_files() ? tr("yes") : tr("no"),
                            extras::temporal_ffx_available() ? tr("yes") : tr("no"), extras::ffx_fg_files() ? tr("yes") : tr("no"),
                            extras::temporal_xess_available() ? tr("yes") : tr("no"));
    if (extras::framegen_requested() && (m.edit.display.vsync || m.edit.extras.latency.mode != extras::LatencyMode::Off))
        ImGui::TextColored(kOrange, "%s", tr("Frame generation works best with vsync and low latency off (Frame rate tab). With vsync on, the game "
                                             "renders at most half the display's refresh rate."));
}

// The selector holds the saved choice. Report the actual signal and the window texture
// being presented separately, including Auto on an SDR monitor and Native transitions.
const char* active_hdr(const extras::HdrState& hs) {
    if (hs.output == extras::OutputKind::Sdr8) return "Active: SDR";
    if (hs.native_frame) return hs.output == extras::OutputKind::ScRgb ? "Active: Native scRGB" : "Active: Native HDR10";
    return hs.output == extras::OutputKind::Hdr10 ? "Active: HDR10" : "Active: scRGB";
}

constexpr const char* kHdrHelp = "On requests the game's HDR picture. Auto uses it when the operating system has HDR enabled for this display.";
constexpr const char* kAutoHdr = "Auto follows the display's HDR setting";
constexpr const char* kShadowHelp = "2.2 (TV) darkens near-black tones";
constexpr const char* kNativeUiBrightness = "Use the game's Brightness menu";
constexpr const char* kSharedUiBrightness = "Shared with the game's Brightness menu";
constexpr const char* kNativeHighlights = "Off limits highlights to paper white";
constexpr const char* kNativeBoost = "1 keeps the original highlights. 2 brightens them.";
constexpr const char* kNativeShadowNames[] = {"Original", "2.2 (TV)"};

void hdr_group(UiHost& host, Menu& m) {
    extras::HdrSettings& h = m.edit.extras.hdr;
    const auto& boot = m.boot.extras.hdr;
    const auto hs = extras::hdr_state();
    auto locked = [](const char* key, const char* value) {
        const auto source = !std::strcmp(config_source("hdr", key), "env") ? config_env_name("hdr", key) : std::string("ObeliskChamber.ini [hdr] ") + key;
        ImGui::TextDisabled(tr("%s (set by %s)"), tr(value), source.c_str());
    };
    section("HDR");
    if (begin_rows("hdr")) {
        const bool mode_fixed = config_has("hdr", "mode");
        row(m, "HDR output", mode_fixed ? When::Info : When::Live, kHdrHelp);
        const char* mode_name = kHdrModeNames[static_cast<int>(boot.mode)];
        if (mode_fixed) locked("mode", mode_name);
        else {
            int mode = static_cast<int>(h.mode);
            if (combo(m, "##hm", &mode, kHdrModeNames, static_cast<int>(std::size(kHdrModeNames)))) {
                h.mode = static_cast<extras::HdrMode>(mode);
                apply(host, m);
            }
        }
        const bool format_fixed = config_has("hdr", "format");
        row(m, "Signal", format_fixed ? When::Info : When::Live, "HDR10 and scRGB carry the same picture. Auto prefers HDR10 when available.");
        const char* format_name = kHdrFormatNames[static_cast<int>(boot.format)];
        if (format_fixed) locked("format", format_name);
        else {
            int fmt = static_cast<int>(h.format);
            if (combo(m, "##hf", &fmt, kHdrFormatNames, 3)) {
                h.format = static_cast<extras::HdrFormat>(fmt);
                apply(host, m);
            }
        }
        row(m, "Peak brightness", When::Live, "Peak brightness in nits. Auto uses the display's peak.");
        if (slider(m, "##pk", &h.peak_nits, 0, 4000, 50, h.peak_nits <= 0 ? tr("auto") : tr("%.0f nits"), nullptr, 0, 200)) apply(host, m);
        row(m, "Paper white", When::Live, "Ordinary white in nits. Auto follows Windows SDR brightness.");
        if (slider(m, "##pw", &h.paper_white_nits, 0, 500, 10, h.paper_white_nits <= 0 ? tr("auto") : tr("%.0f nits"), nullptr, 0, 80)) apply(host, m);
        const bool boost_off = !h.native_highlights;
        row(m, "Highlight boost", boost_off ? When::Info : When::Live, kNativeBoost);
        if (boost_off) ImGui::TextDisabled("%s", tr("Needs Highlights to peak"));
        else if (slider(m, "##hb", &h.highlight_boost, 0.0, 2.0, 0.1, "%.2f")) apply(host, m);
        const bool fixed = config_has("hdr", "native_highlights");
        row(m, "Highlights to peak", fixed ? When::Info : When::Live, kNativeHighlights);
        if (fixed) locked("native_highlights", boot.native_highlights ? "On" : "Off");
        else if (check(m, "##nativeHighlights", &h.native_highlights)) apply(host, m);
        row(m, "Shadow depth", When::Live, kShadowHelp);
        {
            int gi = h.sdr_gamma <= 0 ? 0 : h.sdr_gamma == 2.2 ? 1 : -1;
            if (combo(m, "##sg", &gi, kNativeShadowNames, 2)) {
                h.sdr_gamma = gi == 1 ? 2.2 : 0.0;
                apply(host, m);
            }
        }
        const auto ui = hs.game_pq ? native_ui_brightness() : UiBrightness{};
        row(m, "UI brightness", ui.level < 0 ? When::Info : When::Live, ui.level < 0 ? nullptr : kSharedUiBrightness);
        if (ui.level < 0) ImGui::TextDisabled("%s", tr(hs.game_pq ? kNativeUiBrightness : "Needs active HDR output"));
        else {
            int level = ui.level;
            islider(m, "##nativeUi", &level, 0, 10, 1, "%d / 10");
            if (level != ui.level) set_native_ui_brightness(ui, level);
        }
        row(m, "Wider colour", When::Live, "0 keeps the game's colours. Higher values make saturated colours more vivid while preserving greys.");
        if (slider(m, "##ge", &h.gamut_expand, 0.0, 1.0, 0.05, "%.2f")) apply(host, m);
        end_rows();
    }
    ImGui::TextDisabled("%s", tr(active_hdr(hs)));
    if (hs.output != extras::OutputKind::Sdr8) {
        ImGui::TextDisabled(tr("Paper white %.0f nits, peak %.0f nits"), hs.paper_white_nits, hs.peak_nits);
    }
}

constexpr const char* kAnisoNames[] = {"Game default", "2x", "4x", "8x", "16x"};
constexpr int kAnisoValues[] = {0, 2, 4, 8, 16};

constexpr const char* kPresets[] = {"Neutral", "Vivid"};
int picture_preset_index(const extras::PictureSettings& c) {
    int preset = c.controls_neutral() ? 0 : -1;
    extras::PictureSettings vivid;
    extras::picture_preset("vivid", &vivid);
    if (c.contrast == vivid.contrast && c.saturation == vivid.saturation && c.black == vivid.black && c.gamma == vivid.gamma && c.tone_neutral()) preset = 1;
    return preset;
}

struct PictureSlider {
    const char* label;
    const char* id;
    double extras::PictureSettings::*field;
    double lo, hi, step;
    const char* fmt;
    const char* help;
};
constexpr PictureSlider kPictureSliders[] = {
    {"Contrast", "##ct", &extras::PictureSettings::contrast, 0.5, 1.5, 0.05, "%.2f", "Spreads the tones from mid grey; 1 is the game's own."},
    {"Saturation", "##sa", &extras::PictureSettings::saturation, 0.0, 2.0, 0.05, "%.2f", "Colour intensity; 0 is grey, 1 the game's own."},
    {"Black level", "##bl", &extras::PictureSettings::black, -0.5, 0.25, 0.01, "%.2f", "Below 0 pulls dark tones to black, above 0 lifts them."},
    {"Gamma", "##gm", &extras::PictureSettings::gamma, 0.5, 2.0, 0.05, "%.2f", "Mid-tone brightness: above 1 brightens."},
    {"Exposure", "##ex", &extras::PictureSettings::exposure, -2.0, 2.0, 0.1, "%.1f stops", "Brightness of the whole picture in camera stops; bright parts roll off instead of clipping. 0 is the game's own."},
    {"Shadows", "##sh", &extras::PictureSettings::shadows, -1.0, 1.0, 0.05, "%.2f", "Above 0 brightens dark tones, below 0 deepens them; black, mid-tones and highlights stay."},
    {"Highlights", "##hi", &extras::PictureSettings::highlights, -1.0, 1.0, 0.05, "%.2f", "Above 0 brightens bright tones, below 0 tames them; shadows and mid-tones stay."},
    {"Highlight colour", "##hs", &extras::PictureSettings::highlight_saturation, 0.0, 2.0, 0.05, "%.2f", "Below 1 bright tones fade toward white, above 1 they keep more colour."}
};

void picture_group(UiHost& host, Menu& m) {
    extras::PictureSettings& c = m.edit.extras.picture;
    section("Picture");
    if (begin_rows("pic")) {
        row(m, "Texture filtering", When::Live,
            "Anisotropic filtering: sharper textures on floors and walls seen at a slant. Game default keeps what the game asks for; the others are a "
            "minimum on every filtered texture. Higher costs a little GPU time.");
        int aniso = -1;
        for (int i = 0; i < 5; ++i)
            if (kAnisoValues[i] == m.edit.display.anisotropy) aniso = i;
        if (combo(m, "##af", &aniso, kAnisoNames, 5, "Other (set in controls.ini)")) {
            m.edit.display.anisotropy = kAnisoValues[aniso];
            apply(host, m);
        }
        row(m, "Preset", When::Live, "Neutral is the game's own picture; Vivid adds a little contrast and colour.");
        int preset = picture_preset_index(c);
        if (combo(m, "##pp", &preset, kPresets, 2, "Custom")) {
            extras::picture_preset(preset == 0 ? "neutral" : "vivid", &c);
            extras::set_picture_live(c);
            apply(host, m);
        }
        for (const auto& s : kPictureSliders) {
            row(m, s.label, When::Live, s.help);
            bool d = false;
            const bool commit = slider(m, s.id, &(c.*s.field), s.lo, s.hi, s.step, tr(s.fmt), &d);
            if (d || commit) extras::set_picture_live(c);   // shows while dragged
            if (commit) apply(host, m);
        }
        row(m, "Dither", When::Live, "Fine grain of one code value against banding in smooth gradients such as skies and fog. Only where the colours were worked on (HDR, or any setting above).");
        if (check(m, "##di", &c.dither)) {
            extras::set_picture_live(c);
            apply(host, m);
        }
        end_rows();
    }
}

// The tier a running render scale reads as, named the way the ratio list names it. The percent comes from the pass's own extents, so a
// hand-written render_ratio (0.7) or a resolution the game picked itself shows its nearest tier beside the exact percent.
const char* live_tier_name(int percent) {
    if (percent <= 0) return "unknown";
    if (percent >= 99) return "native (DLAA)";
    if (percent >= 95) return "near native";
    if (percent >= 67) return "quality";
    if (percent >= 59) return "balanced";
    if (percent >= 50) return "performance";
    if (percent >= 33) return "ultra performance";
    return "below ultra performance";
}

// Graphics > Live render state (render_status.h): what ran, at which sizes, and whether frame generation really inserts frames. Read only:
// both readouts use the same snapshot, even if a new scene arrives while the page is open.
void live_status_group(const render_status::Snapshot& s) {
    // The same numbers in the log, once a second, while the page is open: what the rows say can be checked against the render thread's own
    // lines (nvn.dlss: network 2: first evaluation ...) without a screenshot.
    if (nxrt::log_enabled(nxrt::LogLevel::Debug)) {
        static uint64_t last = 0;
        const uint64_t now = FrameLimiter::now_ns();
        if (!last || now - last >= 1000000000ull) {
            last = now;
            NXLOG_D(kTag,
                    "live render state: %s (%s), seen %d, upscaler %s -> %s (fallback %d)%s%s, render %dx%d -> %dx%d (%d%%), screen %dx%d, "
                    "frame generation %s (dlss %d, fsr3 %d), pause %s, status %u, %u game frames, %u shown, %u generated (%.1f -> %.1f fps), measured %d",
                    gfx::renderer_text(picture_name(s.picture)), gfx::renderer_text(*s.detail ? s.detail : s.why), s.seen ? 1 : 0,
                    render_status::backend_name(s.configured), render_status::backend_name(s.actual), s.fallback ? 1 : 0,
                    s.reason[0] ? ", reason: " : "", s.reason, s.render_w, s.render_h, s.output_w, s.output_h, s.percent, s.screen_w, s.screen_h,
                    render_status::framegen_name(s.fg), s.fg_dlss ? 1 : 0, s.fg_ffx ? 1 : 0, render_status::pause_name(s.pause), s.status,
                    s.game_frames, s.shown_frames, s.generated, s.game_fps, s.shown_fps, s.measured ? 1 : 0);
        }
    }
    section("Live render state");
    if (!s.screen_w && !s.seen && s.fg == render_status::FrameGen::Unknown) {
        ImGui::TextDisabled("%s", tr("Nothing has been rendered yet."));
        return;
    }
    ImGui::Text(tr("Scene: %s"), tr(picture_name(s.picture)));
    if (*s.why) ImGui::TextWrapped("%s", tr(s.why));
    if (s.seen) {
        // The backend that really ran, and the one the configuration asked for when they differ.
        if (s.actual == render_status::Backend::Unknown)
            ImGui::TextUnformatted(tr("No upscaler ran on this scene."));
        else if (s.fallback)
            ImGui::Text(tr("Upscaler: %s -> %s (fell back)"), tr(render_status::backend_name(s.configured)),
                        tr(render_status::backend_name(s.actual)));
        else
            ImGui::Text(tr("Upscaler: %s (%s)"), tr(render_status::backend_name(s.actual)),
                        s.configured == render_status::Backend::Auto ? tr("chosen by Auto") : tr("as configured"));
        if (s.failed_native != render_status::Backend::Unknown)
            ImGui::TextWrapped(tr("%s could not run on the {renderer} scene."), tr(render_status::backend_name(s.failed_native)));
        else if (s.fallback && s.reason[0]) ImGui::TextWrapped("%s", s.reason);
        // The pass's own extents: the input it upscaled and the output it wrote.
        if (s.output_w > 0 && s.actual == render_status::Backend::Unknown)
            ImGui::Text(tr("Render %d x %d -> %d x %d (%d%%)"), s.render_w, s.render_h, s.output_w, s.output_h, s.percent);
        else if (s.output_w > 0)
            ImGui::Text(tr("Render %d x %d -> %d x %d (%d%%, %s)"), s.render_w, s.render_h, s.output_w, s.output_h, s.percent,
                        tr(live_tier_name(s.percent)));
        if (s.screen_w > 0 && (s.screen_w != s.output_w || s.screen_h != s.output_h))
            ImGui::Text(tr("Screen %d x %d"), s.screen_w, s.screen_h);
    }
    // Frame generation: the backend, its lifecycle, and the presents it counted in the last window.
    const char* backend = s.fg_dlss ? tr("DLSS Frame Generation") : s.fg_ffx ? tr("FSR 3 frame generation") : tr("none");
    ImGui::Text(tr("Frame generation: %s (%s)"), tr(render_status::framegen_name(s.fg)), backend);
    if (s.fg == render_status::FrameGen::Paused && s.pause != render_status::Pause::None)
        ImGui::TextWrapped(tr("Why it is paused: %s"), tr(render_status::pause_name(s.pause)));
    if (s.measured && s.game_frames > 0) {
        // Three separate numbers, because the backend's own count covers every present: the game's frames, what reached the display, and
        // the extra frames the difference proves.
        ImGui::Text(tr("Last window: %u game frames, %u frames shown, %u generated (%.1f -> %.1f fps)"), s.game_frames, s.shown_frames, s.generated,
                    s.game_fps, s.shown_fps);
        if (s.fg == render_status::FrameGen::Generating && s.generated == 0)
            ImGui::TextColored(kOrange, "%s", tr("Set up, but no extra frame was presented in the last window: not confirmed to be inserting frames."));
    } else if (s.fg == render_status::FrameGen::Ready) {
        ImGui::TextColored(kOrange, "%s", tr("Set up, actual frame insertion not confirmed yet."));
    }
    if (s.fg_dlss && s.status) ImGui::TextDisabled(tr("Streamline status %u"), s.status);
}

// One control over the live picture. Keep the pending settings separate from the active HDR
// output, just as in the full menu. The game can still be running in SDR after selecting HDR.
enum Adjustment {
    Output, Signal, HighlightsToPeak, Peak, White, Boost, ShadowDepth, UiWhite, Gamut,
    Preset, FirstSlider, Dither = FirstSlider + std::size(kPictureSliders), ScaleFilter, Sharpness, Blind, Strength, Count
};

int first_adjustment(PicturePage page) {
    switch (page) {
        case PicturePage::Hdr: return Output;
        case PicturePage::Filter: return ScaleFilter;
        case PicturePage::ColourBlind: return Blind;
        case PicturePage::Strength: return Strength;
        default: return Preset;
    }
}

const char* adjustment_label(int index) {
    constexpr const char* hdr[] = {"HDR output", "Signal", "Highlights to peak", "Peak brightness", "Paper white", "Highlight boost",
                                   "Shadow depth", "UI brightness", "Wider colour"};
    static_assert(std::size(hdr) == Preset - Output);
    constexpr const char* tail[] = {"Dither", "Filter", "Sharpness", "Colour Blind Filter", "Filter Strength"};
    static_assert(std::size(tail) == Count - Dither);
    if (index < Preset) return hdr[index];
    if (index == Preset) return "Preset";
    if (index >= Dither) return tail[index - Dither];
    return kPictureSliders[index - FirstSlider].label;
}

struct PictureValue {
    const char* label = "";
    char text[80] = {};
    const char* note = "";
    bool changed = false;
};

PictureValue picture_value(play::Settings& edit, const extras::HdrSettings& boot, int index, int dir, const extras::HdrState& hs, UiBrightness ui) {
    auto& h = edit.extras.hdr;
    auto& p = edit.extras.picture;
    auto& u = edit.extras.upscale;
    PictureValue v;
    v.label = adjustment_label(index);
    if (index == UiWhite) {
        if (ui.level < 0) {
            std::snprintf(v.text, sizeof v.text, "--");
            v.note = hs.game_pq ? kNativeUiBrightness : "Needs active HDR output";
        } else {
            const int level = std::clamp(ui.level + dir, 0, 10);
            if (level != ui.level) set_native_ui_brightness(ui, level);
            std::snprintf(v.text, sizeof v.text, "%d / 10", level);
            v.note = kSharedUiBrightness;
        }
        return v;   // This belongs to the game's settings, never controls.ini.
    }
    const auto choice = [&](int current, const auto& names) {
        const int count = static_cast<int>(std::size(names));
        const int next = !dir ? current : current < 0 ? (dir > 0 ? 0 : count - 1) : (current + count + dir) % count;
        v.changed = next != current;
        std::snprintf(v.text, sizeof v.text, "%s", tr(next >= 0 && next < count ? names[next] : "Custom"));
        return next;
    };
    const auto number = [&](double& x, double lo, double hi, double step, const char* fmt = "%.2f", double minimum = 0) {
        if (dir) {
            const double next = stepped(x, dir, lo, hi, step, minimum);
            v.changed = x != next;
            x = next;
        }
        if (minimum && !x) std::snprintf(v.text, sizeof v.text, "%s", tr("auto"));
        else std::snprintf(v.text, sizeof v.text, tr(fmt), x);
    };
    constexpr const char* toggle[] = {"Off", "On"};
    if (index <= HighlightsToPeak) {
        const char* key = index == Output ? "mode" : index == Signal ? "format" : "native_highlights";
        const bool fixed = config_has("hdr", key);
        if (fixed) {
            const char* value = index == Output ? kHdrModeNames[static_cast<int>(boot.mode)]
                              : index == Signal ? kHdrFormatNames[static_cast<int>(boot.format)] : toggle[boot.native_highlights];
            std::snprintf(v.text, sizeof v.text, "%s", tr(value));
            v.note = "Set by configuration";
            return v;
        }
        if (index == Output) {
            h.mode = static_cast<extras::HdrMode>(choice(static_cast<int>(h.mode), kHdrModeNames));
            if (h.mode == extras::HdrMode::Auto) v.note = kAutoHdr;
            else if (h.mode == extras::HdrMode::On && !hs.game_pq && !v.changed) v.note = "No HDR signal available";
            else if (h.mode == extras::HdrMode::On && !hs.native_frame) v.note = "Waiting for the game's HDR10 picture";
        } else if (index == Signal) {
            h.format = static_cast<extras::HdrFormat>(choice(static_cast<int>(h.format), kHdrFormatNames));
            v.note = hs.output == extras::OutputKind::Sdr8 ? "Needs active HDR output" : "Same HDR picture, different encoding";
        } else {
            h.native_highlights = choice(h.native_highlights, toggle) != 0;
            v.note = hs.game_pq ? kNativeHighlights : "Needs active HDR output";
        }
    } else if (index < Preset) {
        if (!hs.game_pq) v.note = "Needs active HDR output";
        else if (index == Boost) v.note = kNativeBoost;
        else if (index == ShadowDepth) v.note = kShadowHelp;
        switch (index) {
            case Peak: number(h.peak_nits, 0, 4000, 50, "%.0f nits", 200); break;
            case White: number(h.paper_white_nits, 0, 500, 10, "%.0f nits", 80); break;
            case Boost:
                if (!h.native_highlights) {
                    std::snprintf(v.text, sizeof v.text, "%s", tr("Off"));
                    v.note = "Needs Highlights to peak";
                } else number(h.highlight_boost, 0, 2, 0.1);
                break;
            case ShadowDepth: {
                const int i = choice(h.sdr_gamma <= 0 ? 0 : h.sdr_gamma == 2.2 ? 1 : -1, kNativeShadowNames);
                if (v.changed) h.sdr_gamma = i ? 2.2 : 0;
                break;
            }
            case Gamut: number(h.gamut_expand, 0, 1, 0.05); break;
        }
    } else if (index == Preset) {
        const int i = choice(picture_preset_index(p), kPresets);
        if (v.changed) extras::picture_preset(i ? "vivid" : "neutral", &p);
    } else if (index < Dither) {
        const auto& s = kPictureSliders[index - FirstSlider];
        number(p.*s.field, s.lo, s.hi, s.step, s.fmt);
        if (s.field == &extras::PictureSettings::shadows) v.note = "Left deepens dark tones. Right lifts them.";
    } else if (index == Dither) {
        p.dither = choice(p.dither, toggle) != 0;
    } else if (index == ScaleFilter || index == Sharpness) {
        if (index == ScaleFilter) {
            constexpr const char* filters[] = {"Bilinear", "FSR 1", "NIS"};
            int i = -1;
            for (int j = 0; j < 3; ++j) if (u.mode == kScaleModes[j]) i = j;
            i = choice(i, filters);
            if (v.changed) u.mode = kScaleModes[i];
        } else number(u.sharpness, 0, 1, 0.05);
        v.note = "FSR 1 and NIS only apply when enlarging the output";
    } else if (index == Blind) {
        constexpr const char* types[] = {"Off", "Protanopia", "Deuteranopia", "Tritanopia"};
        p.colour_blind = choice(p.colour_blind, types);
    } else {
        number(p.colour_blind_strength, 0, 1, 0.05);
        std::snprintf(v.text, sizeof v.text, "%.0f%%", p.colour_blind_strength * 100);
        if (!p.colour_blind) v.note = "Colour Blind Filter is off";
    }
    return v;
}

// Keep the configured face for translations and custom fonts. For English, use a local serif face
// when the overlay supports adding a font while open. The ImGui atlas owns it.
ImFont* picture_font() {
    ImFontAtlas* fonts = ImGui::GetIO().Fonts;
    for (auto* font : fonts->Fonts)
        if (!std::strcmp(font->GetDebugName(), "Picture controls")) return font;
    const auto lang = config_get_str("gfx", "ui_language", "auto");
    if (!fonts->Locked && config_get_str("gfx", "ui_font").empty() && (lang.empty() || lang == "auto" || lang == "en" || lang == "en-US")) {
#ifdef _WIN32
        const char* path = "C:/Windows/Fonts/georgia.ttf";
#else
        const char* path = "/usr/share/fonts/truetype/dejavu/DejaVuSerif.ttf";
#endif
        ImFontConfig cfg;
        std::snprintf(cfg.Name, sizeof cfg.Name, "Picture controls");
        cfg.Flags |= ImFontFlags_NoLoadError;
        if (auto* font = fonts->AddFontFromFileTTF(path, 0, &cfg)) return font;
    }
    return ImGui::GetFont();
}

// Draw only the bottom plaque. The host composites it after picture processing, including on HDR swapchains.
bool picture_strip(UiHost& host, Menu& m) {
    const ImVec2 screen = ImGui::GetIO().DisplaySize;
    if (!m.picture_font) m.picture_font = picture_font();
    const float w = std::min(px(684), screen.x - px(16)), h = px(78);
    ImGui::SetNextWindowPos(ImVec2(screen.x * 0.5f, screen.y * .90f), ImGuiCond_Always, ImVec2(0.5f, 1));
    ImGui::SetNextWindowSize(ImVec2(w, h));
    ImGui::Begin("##picture_strip", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                                            ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoNav);
    const ImVec2 at = ImGui::GetWindowPos();
    auto* dl = ImGui::GetWindowDrawList();
    const auto pos = [&](float x, float y) { return ImVec2(at.x + x, at.y + px(y)); };
    const ImU32 gold = IM_COL32(236, 209, 153, 255), ivory = IM_COL32(255, 245, 218, 255);
    // An opaque backing keeps HDR highlights from washing out the calibration text.
    dl->AddRectFilledMultiColor(at, pos(w, 78), IM_COL32(16, 53, 61, 255), IM_COL32(8, 33, 40, 255),
                               IM_COL32(4, 23, 29, 255), IM_COL32(8, 36, 43, 255));
    dl->AddRect(pos(px(1), 1), pos(w - px(1), 77), gold, 0, px(1));
    dl->AddRect(pos(px(4), 4), pos(w - px(4), 74), IM_COL32(169, 160, 124, 150));
    for (float x : {px(8), w - px(8)})
        for (float y : {8.f, 70.f}) {
            dl->AddQuad(pos(x, y - 4), pos(x + px(4), y), pos(x, y + 4), pos(x - px(4), y), gold, px(1));
        }
    const auto value_l = pos(w * .54f - px(20), 9), value_r = pos(w - px(10), 40);
    dl->AddRectFilled(value_l, value_r, IM_COL32(82, 76, 46, 210), px(16));
    dl->AddRect(value_l, value_r, IM_COL32(191, 162, 101, 210), px(16), px(1));
    dl->AddLine(pos(px(14), 44), pos(w - px(14), 44), IM_COL32(193, 170, 128, 120));
    const auto centre = [&](float left, float right, float y, const char* text, ImU32 color) {
        const float base = px(y < 44 ? 22 : 17);
        const float width = m.picture_font->CalcTextSizeA(base, FLT_MAX, 0, text).x;
        const float size = base * std::min(1.f, (right - left) / std::max(1.f, width));
        dl->AddText(m.picture_font, size, pos((left + right - width * size / base) * .5f, y - size / px(2)), color, text);
    };
    const auto arrow = [&](const char* id, float x, ImGuiDir d) {
        ImGui::SetCursorScreenPos(pos(x - px(16), 10));
        ImGui::PushItemFlag(ImGuiItemFlags_ButtonRepeat, true);
        const bool hit = ImGui::InvisibleButton(id, ImVec2(px(32), px(30)));
        ImGui::PopItemFlag();
        const float dx = d == ImGuiDir_Left ? -1.f : d == ImGuiDir_Right ? 1.f : 0.f;
        const float dy = d == ImGuiDir_Up ? -1.f : d == ImGuiDir_Down ? 1.f : 0.f;
        for (float t : {-2.f, 2.f}) {
            const auto a = pos(x + px(dx * (t - 3) - dy * 5), 25 + dy * (t - 3) + dx * 5);
            const auto b = pos(x + px(dx * (t + 2)), 25 + dy * (t + 2));
            const auto c = pos(x + px(dx * (t - 3) + dy * 5), 25 + dy * (t - 3) - dx * 5);
            const auto col = ImGui::IsItemHovered() ? ivory : gold;
            dl->AddLine(a, b, col, px(1.5f));
            dl->AddLine(b, c, col, px(1.5f));
        }
        return hit;
    };
    const bool up = arrow("##up", px(30), ImGuiDir_Up) || pressed(ImGuiKey_GamepadDpadUp, ImGuiKey_UpArrow);
    const bool down = arrow("##down", px(64), ImGuiDir_Down) || pressed(ImGuiKey_GamepadDpadDown, ImGuiKey_DownArrow);
    m.adjustment = (m.adjustment + Count + int(down) - int(up)) % Count;
    const auto hs = extras::hdr_state();
    const auto ui = hs.game_pq && m.adjustment < Preset ? native_ui_brightness() : UiBrightness{};
    const auto& hdr = m.edit.extras.hdr;
    const bool adjustable = (m.adjustment != UiWhite || ui.level >= 0) &&
                            !(m.adjustment == Boost && !hdr.native_highlights);
    const bool left = adjustable && (arrow("##left", w * .54f, ImGuiDir_Left) || pressed(ImGuiKey_GamepadDpadLeft, ImGuiKey_LeftArrow));
    const bool right = adjustable && (arrow("##right", w - px(30), ImGuiDir_Right) || pressed(ImGuiKey_GamepadDpadRight, ImGuiKey_RightArrow));
    const auto v = picture_value(m.edit, m.boot.extras.hdr, m.adjustment, int(right) - int(left), hs, ui);
    if (v.changed) apply(host, m);
    centre(px(84), w * .54f - px(18), 25, tr(v.label), ivory);
    centre(w * .54f + px(18), w - px(48), 25, v.text, gold);
    centre(px(12), px(176), 59, tr(active_hdr(hs)), gold);
    centre(px(182), w - px(102), 59, tr(*v.note ? v.note : "Up / down select    Left / right adjust"), ivory);
    ImGui::SetCursorScreenPos(pos(w - px(98), 46));
    const bool done = ImGui::InvisibleButton("##back", ImVec2(px(88), px(26)));
    centre(w - px(98), w - px(10), 59, tr("B / Esc Back"), ImGui::IsItemHovered() ? ivory : gold);
    ImGui::End();
    return done || ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false);
}

void graphics_page(UiHost& host, Menu& m, gfx::Overlay& ov) {
    if (int key = ov.blocked_comparison_key())
        ImGui::TextWrapped(tr("The comparison key is disabled. Your controls already use %s."), play::input_name({play::InKind::Key, key}).c_str());
    if (int key = ov.blocked_mark_key())
        ImGui::TextWrapped(tr("The mark key is disabled. Your controls already use %s."), play::input_name({play::InKind::Key, key}).c_str());
    resolution_group(m);
    const auto live = render_status::live_snapshot();
    upscaler_group(m, live);
    live_status_group(live);
    if (button(m, "Adjust over gameplay")) {
        m.preview = true;
        m.adjustment = Preset;
        m.from_options = false;
    }
    hdr_group(host, m);
    picture_group(host, m);
}

// ---- Frame rate -------------------------------------------------------------------------------------------------------------------------
constexpr const char* kLatencyNames[] = {"Off", "Auto", "On", "Boost"};

void fps_name(int v, char* buf, size_t n) {
    if (v < 0) std::snprintf(buf, n, "%s", tr("Refresh rate"));
    else if (v == 0) std::snprintf(buf, n, "%s", tr("Unlimited"));
    else std::snprintf(buf, n, tr("%d fps"), v);
}

void framerate_page(UiHost& host, Menu& m, const play::LiveStatus& live, gfx::Overlay& ov) {
    const ClockInfo ck = clock_info();
    section("The game's frame rate");
    ImGui::TextWrapped("%s", tr("The game steps its world by its own frame rate. A change applies at once in gameplay, else from the next gameplay scene."));
    if (begin_rows("game")) {
        const IniKey& k60 = *ini_key("fefw", "fps60");
        const IniKey& k120 = *ini_key("fefw", "fps120");
        const IniKey& k240 = *ini_key("fefw", "fps240");
        row(m, "Gameplay frame rate", When::Live,
            "30 is the game's own. 60 runs gameplay at 60 at the right speed. 120 needs a fast PC. "
            "Frame-rate fixes below keep frame-counted effects at their 30 fps speed.");
        if (!(ini_env(k60) || ini_env(k120) || ini_env(k240))) {
            const auto is_on = [](const IniKey& k) { return normalized(k, ini_now(k)) == "1"; };
            // The testing rate is file-only. Choosing a normal rate clears it.
            int idx = is_on(k240) ? -1 : is_on(k120) ? 2 : is_on(k60) ? 1 : 0;
            constexpr const char* kNames[] = {"30 (the game's own)", "60", "120"};
            if (combo(m, "##rate", &idx, kNames, 3, "240 fps (testing)")) {
                if (is_on(k240)) ini_put(m, k240, "0");
                if (idx == 2) ini_put(m, k120, "1");
                else {
                    ini_put(m, k60, idx == 1 ? "1" : "0");
                    if (is_on(k120)) ini_put(m, k120, "0");
                }
            }
        } else {
            std::string locks;
            for (const IniKey* key : {&k60, &k120, &k240}) {
                if (!ini_env(*key)) continue;
                if (!locks.empty()) locks += " / ";
                locks += config_env_name(key->sec, key->key);
            }
            const char* rate = ck.fps240 ? "240 fps (testing)" : ck.fps120 ? "120 fps" : ck.fps60 ? "60 fps" : "30 fps";
            ImGui::TextDisabled(tr("%s (set by %s)"), tr(rate), locks.c_str());
        }
        constexpr const char* kSmooth[] = {"Auto (on at 60 and 120)", "On", "Off"};
        constexpr const char* kSmoothVals[] = {"auto", "1", "0"};
        ini_combo_row(m, *ini_key("fefw", "smooth_step"), "Smooth time step",
                      "Keeps the game clock exact when frames are uneven: the game's step plus a quarter of the time it still owes.", kSmooth,
                      kSmoothVals, 3);
        constexpr const char* kFix[] = {"On", "Off"};
        constexpr const char* kFixVals[] = {"1", "0"};
        ini_combo_row(m, *ini_key("fefw", "frame_fixes"), "Frame-rate fixes",
                      "At 60 and 120 fps: physics, capes and hair, cutscene shakes, map markers, menu animations and dialogue typing that count frames move at their "
                      "30 fps speed. [fefw] frame_fixes_skip in the ini turns single groups off.", kFix, kFixVals, 2);
        end_rows();
    }
    if (ck.valid)
        ImGui::TextDisabled(tr("Game clock %.3fx real time over %d s (1.000 is right), target %d fps, display rate %d, step %.2f frames"), ck.rate,
                            ck.window_s, ck.target, ck.display, static_cast<double>(ck.step));
    else
        ImGui::TextDisabled("%s", tr("Game clock: not running yet (title or loading)"));

    play::DisplaySettings& d = m.edit.display;
    section("Presentation");
    if (begin_rows("pres")) {
        row(m, "Vsync", When::Live, "Off: no forced vsync, the lowest latency; works with G-Sync / FreeSync and the frame limit. On: the display paces.");
        if (check(m, "##vs", &d.vsync)) apply(host, m);
        row(m, "Frame limit", When::Live, "Refresh rate follows the display. Gameplay raises lower numeric limits to its own rate. A higher limit does not speed up gameplay.");
        std::vector<std::string> names;
        int idx = -1;
        for (int i = 0; i < static_cast<int>(std::size(kFpsChoices)); ++i) {
            char b[32];
            fps_name(kFpsChoices[i], b, sizeof b);
            names.emplace_back(b);
            if (kFpsChoices[i] == d.fps_cap) idx = i;
        }
        std::vector<const char*> ptrs;
        for (const std::string& s : names) ptrs.push_back(s.c_str());
        char cur[32];
        fps_name(d.fps_cap, cur, sizeof cur);
        if (combo(m, "##cap", &idx, ptrs.data(), static_cast<int>(ptrs.size()), cur)) {
            d.fps_cap = kFpsChoices[idx];
            apply(host, m);
        }
        {
            const int want = ck.fps240 ? 240 : ck.fps120 ? 120 : ck.fps60 ? 60 : 0;      // the gameplay rate the hooks installed at start run at
            const FrameLimiter* l = ov.context().limiter;
            if (want > 0 && d.fps_cap > 0 && d.fps_cap < want)
                ImGui::TextColored(kOrange, tr("Gameplay at %d fps raises this limit to %d fps. The saved limit stays at %d."), want, want, d.fps_cap);
            else if (want > 0 && l && l->target_fps() > 0 && l->target_fps() < want - 1)
                ImGui::TextColored(kOrange, tr("%d fps gameplay is held to %.0f fps by %s: use a faster display, or turn vsync off and set a limit of %d or more."),
                                   want, l->target_fps(), d.vsync ? tr("vsync and the display's refresh rate") : tr("the display's refresh rate (limit: Refresh rate)"), want);
        }
        row(m, "Low latency", When::Restart, "NVIDIA Reflex or AMD Anti-Lag 2, whichever the GPU has. Keep it off with frame generation.");
        int lat = static_cast<int>(m.edit.extras.latency.mode);
        if (combo(m, "##lat", &lat, kLatencyNames, 4)) {
            m.edit.extras.latency.mode = static_cast<extras::LatencyMode>(lat);
            apply(host, m);
        }
        pending_note(m.edit.extras.latency.mode != m.boot.extras.latency.mode, kLatencyNames[static_cast<int>(m.boot.extras.latency.mode)]);
        end_rows();
    }
    const FrameLimiter* lim = ov.context().limiter;
    ImGui::TextDisabled(tr("Now: %.1f fps presented; frame limit %.1f, pacing to %.1f fps (the lower of the limit and the game's rate); present mode %s"),
                        live.fps, lim ? lim->target_fps() : 0.0, lim ? lim->effective_fps() : 0.0, live.present_mode);
}

// ---- Audio ------------------------------------------------------------------------------------------------------------------------------
void audio_page(UiHost& host, Menu& m) {
    play::AudioSettings& a = m.edit.audio;
    section("Sound");
    if (begin_rows("aud")) {
        row(m, "Master volume", When::Live, "Everything the game plays.");
        double pct = a.volume * 100.0;
        bool drag = false;
        const bool commit = slider(m, "##vol", &pct, 0, 200, 5, "%.0f%%", &drag);   // 0 to audio::kMaxVolume (200%), as the Recomp Options screen
        if (drag || commit) {
            a.volume = std::clamp(pct / 100.0, 0.0, 2.0);
            audio::set_master_volume(static_cast<float>(a.volume));   // heard while dragged
        }
        if (commit) apply(host, m);
        row(m, "Mute in the background", When::Live, "Silent while the window is not in focus.");
        if (check(m, "##mute", &a.mute_unfocused)) apply(host, m);

        if (!m.audio_loaded) {
            // Stored by endpoint id (two devices with one name stay apart); a repeated name gets " (2)".
            m.audio_devices.clear();
            std::vector<std::string> seen;
            for (const audio::OutputDevice& dev : audio::list_output_devices()) {
                if (dev.id_utf8.empty()) continue;
                const std::string name = dev.name.empty() ? std::string("Output device") : dev.name;
                const int same = 1 + static_cast<int>(std::count(seen.begin(), seen.end(), name));
                seen.push_back(name);
                m.audio_devices.emplace_back(dev.id_utf8, same > 1 ? name + " (" + std::to_string(same) + ")" : name);
            }
            m.audio_loaded = true;
        }
        row(m, "Output device", When::Live, "Where the sound plays. A change opens the new device within a second.");
        std::vector<const char*> names = {"System default"};
        for (const auto& d : m.audio_devices) names.push_back(d.second.c_str());
        int idx = a.device.empty() || a.device == "default" ? 0 : -1;
        for (size_t i = 0; i < m.audio_devices.size() && idx < 0; ++i)   // the id, or a name stored by an older version
            if (a.device == m.audio_devices[i].first || a.device == m.audio_devices[i].second) idx = static_cast<int>(i) + 1;
        if (combo(m, "##dev", &idx, names.data(), static_cast<int>(names.size()), "Not connected")) {
            a.device = idx <= 0 ? "default" : m.audio_devices[static_cast<size_t>(idx - 1)].first;
            apply(host, m);
        }
        end_rows();
        const std::string playing = audio::output_status();   // the route the output takes now, and why spatial isn't playing if so
        if (!playing.empty()) ImGui::TextDisabled(tr("Playing through: %s"), playing.c_str());
    }
}

// ---- Controls ---------------------------------------------------------------------------------------------------------------------------
constexpr const char* kPadSrcLabels[play::kPadSrcCount] = {
    "A / Cross (bottom)", "B / Circle (right)", "X / Square (left)", "Y / Triangle (top)", "LB / L1", "RB / R1", "LT / L2", "RT / R2",
    "Menu / Options", "View / Create", "Left stick click", "Right stick click", "D-pad up", "D-pad down", "D-pad left", "D-pad right"};
constexpr const char* kPadChoiceNames[] = {"Default", "Nothing", "A", "B", "X", "Y", "L", "R", "ZL", "ZR", "Plus", "Minus",
                                           "D-pad up", "D-pad down", "D-pad left", "D-pad right", "Left stick click", "Right stick click"};
constexpr hid::NpadButtonBit kPadChoiceBits[] = {hid::kBtnA,    hid::kBtnB,    hid::kBtnX,    hid::kBtnY,     hid::kBtnL,
                                                 hid::kBtnR,    hid::kBtnZL,   hid::kBtnZR,   hid::kBtnPlus,  hid::kBtnMinus,
                                                 hid::kBtnUp,   hid::kBtnDown, hid::kBtnLeft, hid::kBtnRight, hid::kBtnStickL,
                                                 hid::kBtnStickR};
constexpr int kPadChoiceCount = 18;
constexpr const char* kPromptNames[] = {"Switch (the game's own)", "Xbox", "PlayStation", "Keyboard and mouse", "Auto (the last device used)"};

uint64_t pad_choice_value(int c) { return c == 0 ? play::kPadDefault : c == 1 ? 0 : static_cast<uint64_t>(hid::btn(kPadChoiceBits[c - 2])); }

// The keys of controls.ini's [bindings.*] sections, by the Switch button or stick they drive (read only: they are changed in the file).
struct KeyRowName {
    play::Act act;
    const char* label;
};
constexpr KeyRowName kKeyRows[] = {
    {play::Act::MoveForward, "Move up (left stick)"},  {play::Act::MoveBack, "Move down (left stick)"},
    {play::Act::MoveLeft, "Move left (left stick)"},   {play::Act::MoveRight, "Move right (left stick)"},
    {play::Act::LookUp, "Camera up (right stick)"},    {play::Act::LookDown, "Camera down (right stick)"},
    {play::Act::LookLeft, "Camera left (right stick)"}, {play::Act::LookRight, "Camera right (right stick)"},
    {play::Act::BtnA, "A"}, {play::Act::Confirm, "A"}, {play::Act::BtnB, "B"}, {play::Act::Back, "B"}, {play::Act::BtnX, "X"},
    {play::Act::BtnY, "Y"}, {play::Act::BtnL, "L"}, {play::Act::BtnR, "R"}, {play::Act::BtnZL, "ZL"}, {play::Act::BtnZR, "ZR"},
    {play::Act::BtnPlus, "+ (menu)"}, {play::Act::BtnMinus, "-"}, {play::Act::DpadUp, "D-pad up"}, {play::Act::DpadDown, "D-pad down"},
    {play::Act::DpadLeft, "D-pad left"}, {play::Act::DpadRight, "D-pad right"}, {play::Act::BtnLStick, "Left stick click"},
    {play::Act::BtnRStick, "Right stick click"},
};

void keyboard_section(Menu& m) {
    section("Keyboard");
    ImGui::TextWrapped("%s", tr("The keys each Switch button or stick has. To change them, close the game and edit [bindings.all] in controls.ini."));
    if (!begin_rows("keys")) return;
    std::vector<std::pair<std::string, std::string>> rows;   // label, keys
    auto add = [&](const std::string& label, const std::string& key) {
        for (auto& r : rows)
            if (r.first == label) {
                r.second += ", " + key;
                return;
            }
        rows.push_back({label, key});
    };
    for (const KeyRowName& k : kKeyRows)
        for (const play::Binding& b : m.edit.bindings)
            if (b.act == k.act) {
                std::string key = play::input_name(b.in);
                if (b.ctx != play::Ctx::All) key += std::string(" (") + play::ctx_name(b.ctx) + ")";
                add(k.label, key);
            }
    for (const play::Binding& b : m.edit.bindings) {   // anything else bound (by its settings-file name)
        bool listed = b.act == play::Act::None;
        for (const KeyRowName& k : kKeyRows) listed |= k.act == b.act;
        if (!listed) add(play::act_info(b.act).name, play::input_name(b.in));
    }
    for (const auto& [label, keys] : rows) {
        row(m, label.c_str(), When::Info, nullptr);
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(keys.c_str());
    }
    if (rows.empty()) {
        row(m, "No keys bound", When::Info, nullptr);
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(tr("[bindings.all] in controls.ini"));
    }
    end_rows();
}

// The mouse is the game's own Joy-Con 2 mouse (hid jc2_mouse.h): the game runs its mouse controls with its own settings, and these rows
// set what the PC mouse sends it.
void mouse_section(UiHost& host, Menu& m) {
    section("Mouse");
    ImGui::TextWrapped("%s", tr("The mouse works as the game's Joy-Con 2 mouse: move it and the game switches to its mouse controls (camera in "
                       "bases and dungeons, map cursor in battle, selection in menus); press a key or use the controller and it switches back. "
                       "The game's own speeds are the (Mouse) rows of its System > Settings; System > Mouse Controls lists every button."));
    play::MouseSettings& ms = m.edit.mouse;
    if (begin_rows("mouse")) {
        constexpr const char* kNames[] = {"Automatic (the last device used)", "Always the mouse", "Off"};
        constexpr const char* kVals[] = {"auto", "on", "off"};
        const IniKey& k = *ini_key("input", "jc2_mouse");
        ini_combo_row(m, k, "Mouse controls", "Automatic: moving or clicking the mouse switches the game to its mouse controls, a key or "
                      "the controller switches back. Always: the game stays in its mouse controls. Off: the game never sees a mouse.",
                      kNames, kVals, 3);
        const std::string v = lower(ini_now(k));
        const hid::Jc2MouseMode want = v == "off" ? hid::Jc2MouseMode::Off : v == "on" ? hid::Jc2MouseMode::On : hid::Jc2MouseMode::Auto;
        if (want != hid::jc2_mouse_mode()) hid::jc2_mouse_set_mode(want);
        row(m, "Mouse speed", When::Live, "How far the game's cursor and camera move per mouse count, before the game's own speed settings.");
        if (slider(m, "##jc2s", &ms.jc2_speed, 0.25, 4.0, 0.05, "%.2fx", nullptr, ImGuiSliderFlags_Logarithmic)) apply(host, m);
        row(m, "Wake distance", When::Live, "How far the mouse must move (counts, within a quarter second) to switch to mouse controls.");
        if (slider(m, "##jc2w", &ms.jc2_wake, 0.0, 100.0, 1.0, "%.0f")) apply(host, m);
        row(m, "Capture the mouse", When::Live, "While the game is in its mouse controls the Windows pointer is hidden and held in the "
            "window (the game draws its own cursor). A key, the controller, Alt+Tab or F1 frees it.");
        if (check(m, "##jc2c", &ms.jc2_capture)) apply(host, m);
        const MouseInfo mi = mouse_info();
        const hid::Jc2Stats js = hid::jc2_mouse_stats();
        row(m, "Now", When::Info, nullptr);
        ImGui::AlignTextToFramePadding();
        if (!mi.valid) ImGui::TextDisabled("%s", tr("the game has not set up its mouse yet"));
        else ImGui::Text(tr("%s (mouse used %llu times)"), mi.mode ? tr("mouse controls") : tr("buttons"), static_cast<unsigned long long>(js.engages));
        end_rows();
    }
}

// ---- Haptics ----------------------------------------------------------------------------------------------------------------------------
// How the game's HD Rumble value reaches the pad. The backends live in gfx/haptic.cpp: the standard two-motor rumble always
// works, the DualSense gets real haptics on a cable, a Switch Pro Controller gets HD Rumble packets. The state line reports
// what is actually driving the pad, not what was asked for.
constexpr const char* kHapticNames[] = {"Automatic", "Off", "Standard rumble", "DualSense haptics"};
constexpr int kHapticCount = 4;

void haptic_group(UiHost& host, Menu& m) {
    play::PadSettings& p = m.edit.pad;
    const haptic::Status st = haptic::status();
    section("Haptics");
    if (begin_rows("haptic")) {
        row(m, "Vibration", When::Live,
            "Automatic: DualSense haptics on a cable, HD Rumble for a Switch Pro Controller, the standard rumble for "
            "anything else. A mode change applies at once; if a backend cannot start, the standard rumble takes over.");
        int mode = std::clamp(p.haptic, 0, kHapticCount - 1);
        if (combo(m, "##hap", &mode, kHapticNames, kHapticCount)) {
            p.haptic = mode;
            apply(host, m);
        }
        row(m, "Vibration strength", When::Live,
            "For the haptic backends. Left at -1 the haptics follow the rumble strength above instead, so an untouched "
            "controls.ini keeps one strength knob; 0 silences them.");
        double strength = static_cast<double>(p.haptic_strength);
        if (slider(m, "##haps", &strength, -1.0, 100.0, 1.0, "%.0f%%")) {
            p.haptic_strength = static_cast<int>(std::lround(strength));
            apply(host, m);
        }
        row(m, "Test", When::Info, nullptr);
        const bool can_test = st.running && st.requested != haptic::Mode::Off;
        ImGui::BeginDisabled(!can_test);
        if (button(m, "Buzz once")) haptic::test_start();
        ImGui::EndDisabled();
        end_rows();
    }
    if (!st.dll) ImGui::TextDisabled("%s", tr("renhdrum.dll is not next to the game: the standard rumble only."));
    if (st.device[0] == 0) {
        ImGui::TextDisabled("%s", tr("No pad for the haptics yet."));
    } else {
        ImGui::TextDisabled(tr("%s: %s, %s"), st.device, tr(haptic::backend_name(st.backend)), tr(st.wired ? "on a cable" : "wireless"));
        if (st.detail[0]) ImGui::TextWrapped("%s", tr(st.detail));
        ImGui::TextDisabled(tr("Live: %s; %llu values from the game, %llu packets sent."), st.running ? tr("yes") : tr("no"),
                            static_cast<unsigned long long>(st.pushes), static_cast<unsigned long long>(st.packets));
    }
}

void controls_page(UiHost& host, Menu& m, const play::LiveStatus& live) {
    play::PadSettings& p = m.edit.pad;
    section("Controller");
    if (begin_rows("pad")) {
        row(m, "Face buttons", When::Live,
            "By label: the button printed A is the Switch A (Xbox layout). By position: the bottom button is the Switch B, as on a Switch pad.");
        int lay = p.label_abxy ? 0 : 1;
        constexpr const char* kLayout[] = {"By label (Xbox A = Switch A)", "By position (bottom = Switch B)"};
        if (combo(m, "##lay", &lay, kLayout, 2)) {
            p.label_abxy = lay == 0;
            apply(host, m);
        }
        row(m, "Button prompts", When::Live, "Which button icons the game shows ([prompts] style).");
        int ps = static_cast<int>(m.edit.prompts.style);
        if (combo(m, "##pr", &ps, kPromptNames, play::kPromptStyleCount)) {
            m.edit.prompts.style = static_cast<play::PromptStyle>(ps);
            apply(host, m);
        }
        row(m, "Left stick dead zone", When::Live, "How far the stick moves before it counts, as a share of its travel.");
        if (slider(m, "##dz", &p.stick_deadzone, 0.0, 0.5, 0.01, "%.2f")) apply(host, m);
        row(m, "Right stick dead zone", When::Live, "The same for the right stick (the camera).");
        if (slider(m, "##rdz", &p.right_deadzone, 0.0, 0.5, 0.01, "%.2f")) apply(host, m);
        row(m, "Left stick full tilt at", When::Live, "Lower it if the stick never reaches full speed (it tops out early).");
        if (slider(m, "##smax", &p.stick_max, 0.5, 1.0, 0.01, "%.2f")) apply(host, m);
        row(m, "Trigger threshold", When::Live, "Analog trigger travel that counts as ZL / ZR pressed.");
        if (slider(m, "##trig", &p.trigger_threshold, 0.05, 1.0, 0.05, "%.2f")) apply(host, m);
        row(m, "Rumble", When::Live, nullptr);
        if (check(m, "##rum", &p.rumble)) apply(host, m);
        row(m, "Rumble strength", When::Live, nullptr);
        if (slider(m, "##rums", &p.rumble_scale, 0.0, 2.0, 0.1, "%.1fx")) apply(host, m);
        end_rows();
    }
    if (live.pads == 0) ImGui::TextDisabled("%s", tr("No controller connected."));
    else ImGui::TextDisabled(tr("%d connected: %s (rumble %s)"), live.pads, live.pad_name.c_str(), live.pad_rumble ? tr("yes") : tr("no"));
    haptic_group(host, m);
    mouse_section(host, m);

    section("Button mapping");
    ImGui::TextWrapped("%s", tr("What each controller button presses on the Switch pad. Default keeps the layout above."));
    if (begin_rows("map")) {
        for (int i = 0; i < play::kPadSrcCount; ++i) {
            uint64_t& v = p.remap[i];
            int sel = -1;
            for (int c = 0; c < kPadChoiceCount; ++c)
                if (pad_choice_value(c) == v) sel = c;
            ImGui::PushID(i);
            row(m, kPadSrcLabels[i], When::Live, "Left / right or A to change.");
            if (combo(m, "##map", &sel, kPadChoiceNames, kPadChoiceCount, "Custom (set in controls.ini)")) {
                v = pad_choice_value(sel);
                apply(host, m);
            }
            ImGui::PopID();
        }
        end_rows();
    }
    if (button(m, "Reset the mapping", "Puts every button and key back to its default.")) {
        for (uint64_t& v : p.remap) v = play::kPadDefault;
        apply(host, m);
    }
    keyboard_section(m);
    ImGui::Spacing();
    ImGui::TextDisabled("%s", tr("This menu: F1, or Minus and Plus together on the pad. The game gets no input while it is open."));
}

// ---- Game -------------------------------------------------------------------------------------------------------------------------------
// The languages the game ships (games/ObeliskChamber/ObeliskChamber_data.cpp), by the names the settings service reads (services/common.cpp). "" is Automatic.
// ImGui's font has no CJK glyphs, so the names are English.
constexpr const char* kLangNames[] = {"Automatic (Windows language)", "English (US)",   "English (UK)",           "Japanese",
                                      "French",                       "French (Canada)", "German",                 "Italian",
                                      "Spanish (Spain)",              "Spanish (Latin America)", "Korean",         "Chinese (Simplified)",
                                      "Chinese (Traditional)"};
constexpr const char* kLangVals[] = {"",       "AmericanEnglish", "BritishEnglish", "Japanese", "French", "CanadianFrench", "German",
                                     "Italian", "Spanish",        "LatinAmericanSpanish", "Korean", "SimplifiedChinese", "TraditionalChinese"};
constexpr int kLangCount = 13;

void game_page(UiHost& host, Menu& m) {
    section("Language");
    if (begin_rows("lang")) {
        row(m, "Game language", When::Restart,
            "Sets text and voices on restart. Automatic follows Windows, falling back to English. The [system] language in "
            "ObeliskChamber.ini overrides [tweaks] language in controls.ini.");
        std::string& lang = m.edit.fastboot.language;
        int sel = -1;
        for (int i = 0; i < kLangCount; ++i) {
            const std::string want = kLangVals[i];
            if (want.size() == lang.size() && std::equal(want.begin(), want.end(), lang.begin(), [](char a, char b) { return std::tolower(a) == std::tolower(b); }))
                sel = i;
        }
        if (combo(m, "##lang", &sel, kLangNames, kLangCount, lang.c_str())) {
            lang = kLangVals[sel];
            apply(host, m);
        }
        end_rows();
    }
    section("Movies");
    if (begin_rows("mov")) {
        constexpr const char* kNames[] = {"Play them (AV1 on the CPU)", "Skip them"};
        constexpr const char* kVals[] = {"host", "skip"};
        ini_combo_row(m, *ini_key("media", "movies"), "Movies", "The game's movies are decoded on the CPU (dav1d). Skip ends each one at once, as if it had played out.",
                      kNames, kVals, 2);
        end_rows();
    }
    section("Files");
    ImGui::TextDisabled(tr("Game settings: %s"), config_file_path().empty() ? tr("(none)") : config_file_path().c_str());
    ImGui::TextDisabled(tr("Controls and display: %s"), host.settings_path().c_str());
    ImGui::TextDisabled("%s", tr("Every key: runtime/docs/CONFIG.md"));
    section("About");
    play::draw_about_page(host.settings_path());
}

// ---- Experimental -----------------------------------------------------------------------------------------------------------------------
// Off-by-default features a player may turn on (docs/experimental.json, nxrt/experimental.h; the launcher's Settings > Experimental tab
// shows the same list). On writes the entry's value into ObeliskChamber.ini; off takes the key out again (config_remove), so the key's
// default applies, `auto` included. Every entry is read once, at start. The first tick of a game session asks first.
const char* vendor_names(unsigned mask) {
    switch (mask) {
        case kExpAmd: return "AMD";
        case kExpIntel: return "Intel";
        case kExpNvidia: return "NVIDIA";
        case kExpAmd | kExpIntel: return "AMD and Intel";
        default: return "other";
    }
}

void exp_set(Menu& m, const ExperimentalFeature& f, bool on) {
    std::string err;
    const bool ok = on ? config_write(f.section, f.key, f.on, &err) : config_remove(f.section, f.key, &err);
    if (ok) {
        NXLOG_I(kTag, "experimental: [%s] %s %s %s (applies on restart)", f.section, f.key, on ? "turned on, written to" : "turned off, removed from",
                config_file_path().c_str());
        notify(m, std::string(on ? tr("Turned on") : tr("Turned off")) + ": " + tr(f.title) + "  " + tr("(applies on restart)"));
    } else {
        NXLOG_W(kTag, "cannot %s [%s] %s: %s", on ? "write" : "remove", f.section, f.key, err.c_str());
        notify(m, std::string(tr("Could not save")) + " [" + std::string(f.section) + "] " + f.key + ": " + err, true);
    }
}

// Keep the launcher's full descriptions and test results in the shared catalogue.
std::string experimental_help(const ExperimentalFeature& f) {
    const std::string_view key = f.key;
    if (key == "split_submit_ms") return tr("Splits long GPU batches so work can start sooner when the GPU sets the pace. Results vary by GPU and resolution. See the launcher for measurements.");
    if (key == "pool") return tr("Keeps game threads off efficiency cores on hybrid CPUs with at least seven other performance cores besides the first. Tested only on an i7-13700K.");
    if (key == "intel_shaders") return tr("Uses 32-bit math and omits barriers in branches for Intel GPUs. Press Set up in the launcher to translate all shaders again. Untested on Intel Arc and integrated GPUs.");
    if (key == "astc_gpu_hints") return tr("Shortens GPU texture searches after loading. These textures bypass the cache and must be converted again on each load. Results vary by GPU. See the launcher for measurements.");
    return std::string(tr(f.help)) + "  " + tr(f.tested);
}

void experimental_page(Menu& m) {
    size_t n = 0;
    const ExperimentalFeature* fs = experimental_features(&n);
    for (size_t i = 0; i < n; ++i) {   // what is in force since the start (first visit: nothing was written from here before)
        const std::string id = std::string(fs[i].section) + "." + fs[i].key;
        if (!m.exp_boot.count(id)) m.exp_boot[id] = config_get_str(fs[i].section, fs[i].key, fs[i].def);
    }
    ImGui::PushStyleColor(ImGuiCol_Text, kOrange);
    ImGui::TextWrapped("%s", tr("Experimental: these can crash, look wrong or run slower on your PC. Turn them off before reporting a bug, "
                                "unless a developer asked you to try one. Each applies the next time the game starts."));
    ImGui::PopStyleColor();
    const unsigned gpu = experimental_gpu_vendor();
    bool any_on = false;
    struct Group { const char* id; const char* title; };
    constexpr Group kGroups[] = {{"speed", "Speed"}, {"picture", "Picture"}, {"amd_intel", "For AMD and Intel testers"}};
    for (const Group& g : kGroups) {
        bool open = false;   // the group's heading and table, once it has a row
        for (size_t i = 0; i < n; ++i) {
            const ExperimentalFeature& f = fs[i];
            if (std::strcmp(f.group, g.id) != 0) continue;
            if (!open) {
                section(g.title);
                if (!begin_rows(g.id)) break;
                open = true;
            }
            const std::string help = experimental_help(f);
            row(m, f.title, When::Restart, help.c_str());
            ImGui::PushID(static_cast<int>(i));
            const bool on = experimental_on(f);
            const bool by_env = std::strcmp(config_source(f.section, f.key), "env") == 0;
            any_on = any_on || (on && !f.launcher_only && !by_env);   // only rows Turn all off can change
            const std::string now = config_get_str(f.section, f.key, f.def);
            if (by_env) {
                ImGui::TextDisabled(tr("%s (set by %s)"), now.c_str(), config_env_name(f.section, f.key).c_str());
            } else if (f.launcher_only) {
                ImGui::TextDisabled(tr("%s: change it in the launcher (Settings > Experimental), then press Set up"), on ? tr("On") : tr("Off"));
            } else if (m.exp_confirm == static_cast<int>(i)) {
                ImGui::TextColored(kOrange, "%s", tr("Turn it on? It can crash or look wrong."));
                if (button(m, "Yes, turn it on")) {
                    m.exp_confirmed = true;
                    m.exp_confirm = -1;
                    exp_set(m, f, true);
                }
                ImGui::SameLine();
                if (button(m, "No")) m.exp_confirm = -1;
            } else {
                bool v = on;
                if (check(m, "##on", &v) && v != on) {
                    if (v && !m.exp_confirmed) m.exp_confirm = static_cast<int>(i);
                    else exp_set(m, f, v);
                }
                if (on && std::strcmp(f.compare, "bool") != 0 && lower(now) != lower(f.on)) {   // a value set in the ini by hand
                    ImGui::SameLine();
                    ImGui::TextDisabled(tr("set by hand: %s"), now.c_str());
                }
            }
            if (f.vendors && gpu && !(f.vendors & gpu)) ImGui::TextDisabled(tr("Meant for %s GPUs"), tr(vendor_names(f.vendors)));
            const std::string& boot = m.exp_boot[std::string(f.section) + "." + f.key];
            pending_note(experimental_value_on(f, now) != experimental_value_on(f, boot), boot);
            ImGui::PopID();
        }
        if (open) end_rows();
    }
    ImGui::Spacing();
    ImGui::BeginDisabled(!any_on);
    if (button(m, "Turn all off", "Takes every experimental key out of ObeliskChamber.ini, so the defaults apply at the next start.")) {
        for (size_t i = 0; i < n; ++i)
            if (!fs[i].launcher_only && experimental_on(fs[i]) && std::strcmp(config_source(fs[i].section, fs[i].key), "env") != 0)
                exp_set(m, fs[i], false);
        m.exp_confirm = -1;
    }
    ImGui::EndDisabled();
    ImGui::Spacing();
    ImGui::TextDisabled("%s", tr("Each one is in runtime/docs/CONFIG.md (Kind: Experimental). The log's start lists the ones that are on."));
}

// ---- Debug ------------------------------------------------------------------------------------------------------------------------------
constexpr const char* kLevelNames[] = {"Errors", "Warnings", "Info (default)", "Debug", "Trace"};
constexpr const char* kLevelVals[] = {"error", "warn", "info", "debug", "trace"};

struct PhaseRow { int phase; const char* name; int depth; };
constexpr PhaseRow kPhases[] = {
    {kHpRenderReplay, "Render thread: replay (record and submit)", 0},
    {kHpRenderGpuWait, "waiting for a GPU slot", 1},
    {kHpRenderSubmit, "queue submit", 1},
    {kHpRenderUpload, "texture uploads", 1},
    {kHpRenderPipeline, "pipeline creation", 1},
    {kHpRenderLockWait, "waits on other threads", 1},
    {kHpRenderPresent, "Render thread: present", 0},
    {kHpRenderLimiter, "frame limiter wait", 1},
    {kHpRenderAcquire, "swapchain acquire", 1},
    {kHpRenderPresentEnd, "submit and vkQueuePresent", 1},
    {kHpRenderIdle, "Render thread: idle (waiting for the game)", 0},
    {kHpGameBackpressure, "Game: waiting for the render thread", 0},
    {kHpGameSyncWait, "Game: GPU sync waits", 0},
    {kHpGameSvc, "Game thread: system calls", 0},
    {kHpGameIpc, "service requests", 1},
    {kHpGameWait, "waits and sleeps", 1},
    {kHpFaults, "Write-watch faults (all threads)", 0},
    {kHpPoolImport, "Memory pool imports", 0},
};

void sample_timings(Menu& m, gfx::Renderer* r) {
    const double now = ImGui::GetTime();
    if (m.sample_at >= 0 && now - m.sample_at < 0.5) return;
    const uint64_t frames = r ? r->stats().frames : 0;
    const uint64_t df = frames - m.frames_prev;
    for (int i = 0; i < kHpCount; ++i) {
        const double t = hitch_phase_total_ms(i);
        if (m.sample_at >= 0 && df > 0) m.phase_ms[i] = (t - m.phase_prev[i]) / static_cast<double>(df);
        m.phase_prev[i] = t;
    }
    if (m.sample_at >= 0 && df > 0) m.frame_ms_avg = (now - m.sample_at) * 1000.0 / static_cast<double>(df);
    m.frames_prev = frames;
    m.sample_at = now;
}

// Debug > CPU: the processor (read once), the game's console cores on it, and the load twice a second: the process, every program, memory, and
// the busiest threads (percent of one hardware thread). nxrt/cpu_info.h.
std::string processor_list(uint64_t mask) {
    std::string t;
    for (int b = 0; b < 64; ++b)
        if (mask >> b & 1) t += (t.empty() ? "" : ", ") + std::to_string(b);
    return t;
}

void cpu_log(const Menu& m) {
    std::string lines = "CPU (F1 menu): " + cpu::summary_line();
    if (const char* b = cpu::game_build()) lines += std::string("; game code build ") + b;
    char buf[256];
    std::snprintf(buf, sizeof buf, "\n  load: process %.1f%% (%.2f threads), all programs %.1f%%; working set %.2f GB, committed %.2f GB, RAM free %.2f GB",
                  m.cpu_load.process_pct, m.cpu_load.process_threads, m.cpu_load.system_pct, m.cpu_load.working_set / 1073741824.0,
                  m.cpu_load.committed / 1073741824.0, m.cpu_load.ram_avail / 1073741824.0);
    lines += buf;
    for (const cpu::ThreadLoad& t : m.cpu_threads) {
        std::snprintf(buf, sizeof buf, "\n  %-24s tid %-6u %5.1f%% of a thread, ideal processor %d", t.name.c_str(), t.tid, t.pct, t.ideal);
        lines += buf;
    }
    NXLOG_I(kTag, "%s", lines.c_str());
}

void cpu_group(Menu& m) {
    section("CPU");
    const cpu::Static& c = cpu::info();
    const double now = ImGui::GetTime();
    if (m.cpu_at < 0 || now - m.cpu_at >= 0.5) {
        m.cpu_load = cpu::sample();
        m.cpu_threads = cpu::thread_loads(10);
        m.cpu_at = now;
    }
    ImGui::TextUnformatted(c.brand.empty() ? tr("Unknown processor") : c.brand.c_str());
    char split[96] = "";
    if (c.perf_cores || c.eff_cores)
        std::snprintf(split, sizeof split, tr(" (%d performance with %d threads, %d efficiency)"), c.perf_cores, c.perf_threads, c.eff_cores);
    ImGui::TextDisabled(tr("%d cores%s, %d threads; base clock %.2f GHz; L2 %.1f MB, L3 %.1f MB; %.1f GB of memory"), c.cores, split, c.logical,
                        c.base_mhz / 1000.0, c.l2_kb / 1024.0, c.l3_kb / 1024.0, static_cast<double>(c.ram_total) / 1073741824.0);
    const char* build = cpu::game_build();
    ImGui::TextDisabled(tr("Instruction sets: %s. Game code build: %s."), cpu::features_text(c).c_str(), build ? build : tr("not reported"));
    const kernel::SchedInfo si = kernel::sched_info();
    if (si.active) {
        uint64_t used = 0;
        for (int i = 0; i < si.cores && i < 16; ++i) used |= si.host_masks[i];
        ImGui::TextDisabled(tr("The game's %d console cores: hardware threads %s (%s)"), si.cores, processor_list(used).c_str(),
                            si.soft ? tr("preferred, may move") : tr("pinned"));
    } else {
        ImGui::TextDisabled("%s", tr("The game's console cores: not pinned (fewer hardware threads than console cores, or [sched] console_cores = 0)."));
    }
    const cpu::Load& l = m.cpu_load;
    if (l.valid) {
        ImGui::Text(tr("Load: the game %.0f%% of the CPU (%.1f threads busy), all programs %.0f%%"), l.process_pct, l.process_threads, l.system_pct);
        ImGui::Text(tr("Memory: the game %.2f GB in use, %.2f GB committed; %.1f of %.1f GB free"), l.working_set / 1073741824.0,
                    l.committed / 1073741824.0, l.ram_avail / 1073741824.0, static_cast<double>(c.ram_total) / 1073741824.0);
    } else {
        ImGui::TextDisabled("%s", tr("Load: measuring..."));
    }
    if (!m.cpu_threads.empty() &&
        ImGui::BeginTable("cputhreads", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_BordersInnerV)) {
        ImGui::TableSetupColumn(tr("Busiest threads"), ImGuiTableColumnFlags_WidthStretch, 0.56f);
        ImGui::TableSetupColumn(tr("% of one thread"), ImGuiTableColumnFlags_WidthStretch, 0.22f);
        ImGui::TableSetupColumn(tr("Ideal processor"), ImGuiTableColumnFlags_WidthStretch, 0.22f);
        ImGui::TableHeadersRow();
        for (const cpu::ThreadLoad& t : m.cpu_threads) {
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::TextUnformatted(t.name.c_str());
            ImGui::TableSetColumnIndex(1);
            if (t.pct >= 90.0) ImGui::TextColored(kOrange, "%.0f%%", t.pct);   // a thread that has a hardware thread to itself and still wants more
            else ImGui::Text("%.0f%%", t.pct);
            ImGui::TableSetColumnIndex(2);
            if (t.ideal >= 0) ImGui::Text("%d", t.ideal);
            else ImGui::TextDisabled("-");
        }
        ImGui::EndTable();
        ImGui::TextDisabled("%s", tr("A thread near 100% is busy all the time: it sets the frame rate whatever the GPU does."));
    }
    if (button(m, "Write the CPU details to the log", "Writes the processor details to ObeliskChamber.log, for a bug report.")) {
        cpu_log(m);
        notify(m, tr("CPU details written to the log."));
    }
}

void debug_page(UiHost& host, Menu& m, gfx::Overlay& ov) {
    gfx::Renderer* r = ov.context().renderer;
    section("Frame times");
    {
        static float ft[300];
        const size_t n = frame_times_recent(ft, 300);
        float mx = 0, sum = 0;
        for (size_t i = 0; i < n; ++i) {
            mx = std::max(mx, ft[i]);
            sum += ft[i];
        }
        std::vector<float> sorted(ft, ft + n);
        std::sort(sorted.begin(), sorted.end());
        const float p99 = n ? sorted[std::min(n - 1, static_cast<size_t>(static_cast<double>(n) * 0.99))] : 0.f;
        const float avg = n ? sum / static_cast<float>(n) : 0.f;
        char overlay[128];
        std::snprintf(overlay, sizeof overlay, tr("avg %.2f ms (%.1f fps)  99%% %.1f ms  worst %.1f ms"), avg, avg > 0 ? 1000.0 / avg : 0.0, p99, mx);
        const float top = std::max(34.f, std::ceil(mx / 8.33f) * 8.33f);
        ImGui::PlotLines("##ft", ft, static_cast<int>(n), 0, overlay, 0.f, top, ImVec2(-FLT_MIN, px(110)));
        ImGui::TextDisabled(tr("The last %d presented frames; the scale tops out at %.0f ms (16.7 ms = 60 fps, 33.3 ms = 30 fps)."), static_cast<int>(n),
                            static_cast<double>(top));
    }

    section("Where the frame goes (ms per presented frame, last half second)");
    sample_timings(m, r);
    if (ImGui::BeginTable("phases", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_BordersInnerV)) {
        ImGui::TableSetupColumn(tr("Phase"), ImGuiTableColumnFlags_WidthStretch, 0.62f);
        ImGui::TableSetupColumn(tr("ms / frame"), ImGuiTableColumnFlags_WidthStretch, 0.19f);
        ImGui::TableSetupColumn(tr("share of the frame"), ImGuiTableColumnFlags_WidthStretch, 0.19f);
        ImGui::TableHeadersRow();
        for (const PhaseRow& p : kPhases) {
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            if (p.depth) ImGui::Indent(px(18));
            ImGui::TextUnformatted(tr(p.name));
            if (p.depth) ImGui::Unindent(px(18));
            ImGui::TableSetColumnIndex(1);
            ImGui::Text("%.2f", m.phase_ms[p.phase]);
            ImGui::TableSetColumnIndex(2);
            if (m.frame_ms_avg > 0) ImGui::Text(tr("%.0f%%"), 100.0 * m.phase_ms[p.phase] / m.frame_ms_avg);
        }
        ImGui::EndTable();
    }
    if (r) {
        const gfx::RendererStats rs = r->stats();
        ImGui::Text(tr("Frame %.2f ms on average. GPU, the present pass (output, scaling, this menu): %.2f ms (avg %.2f)."), m.frame_ms_avg,
                    static_cast<double>(rs.gpu_ms_last), static_cast<double>(rs.gpu_ms_avg));
        const VkExtent2D e = r->extent();
        ImGui::TextDisabled(tr("GPU %s; swapchain %u x %u, %u images, present mode %s; %llu frames, %llu swapchains"), ov.context().device->gpu().name.c_str(),
                            e.width, e.height, r->image_count(), gfx::present_mode_name(r->present_mode()),
                            static_cast<unsigned long long>(rs.frames), static_cast<unsigned long long>(rs.swapchain_creates));
    }
    if (const extras::LowLatency* ll = extras::lowlat(); ll && ll->stats().enabled) {
        const extras::LowLatency::Stats st = ll->stats();
        ImGui::TextDisabled(tr("%s: input to present %.2f ms, input to GPU end %.2f ms, sleep %.2f ms"), ll->backend_name(), st.input_to_present_ms,
                            st.input_to_gpu_ms, st.sleep_ms_avg);
    }
    if (const int left = gfx::shader_backlog(); left > 0) ImGui::TextColored(kOrange, tr("Preparing shaders: %d left"), left);
    if (button(m, "Write the last 30 s of frame times to the log", "Writes the frame times of the last 30 seconds to ObeliskChamber.log, for a bug report about stutter.")) {
        NXLOG_I(kTag, "frame times (F1 menu):\n%s", frame_times_summary(30.0).c_str());
        notify(m, tr("Frame time summary written to the log."));
    }

    cpu_group(m);

    section("Game clock");
    const ClockInfo ck = clock_info();
    if (ck.valid)
        ImGui::Text(tr("%.3fx real time over %d s (1.000 is right); target %d fps, display rate %d, step %.2f frames"), ck.rate, ck.window_s, ck.target,
                    ck.display, static_cast<double>(ck.step));
    else
        ImGui::TextDisabled("%s", tr("Not running yet (title or loading)."));
    ImGui::TextDisabled(tr("Hooks at start: fps60 %s, fps120 %s, smooth step %s"), ck.fps60 ? tr("on") : tr("off"), ck.fps120 ? tr("on") : tr("off"), ck.smooth ? tr("on") : tr("off"));

    section("Ultrawide");
    const WideInfo wi = wide_info();
    if (!wi.active) {
        ImGui::TextDisabled("%s", tr("Not installed: the output is 16:9 or narrower, or [fefw] ultrawide = off."));
    } else {
        ImGui::Text(tr("Output %d x %d (%.4fx 16:9). Times each hook changed something:"), wi.out_w, wi.out_h, static_cast<double>(wi.k));
        for (int n = 0; n < WideInfo::kCounters; ++n) {
            ImGui::TextDisabled(tr("%s %llu"), wi.names[n] ? wi.names[n] : "?", static_cast<unsigned long long>(wi.counts[n]));
            if (n % 5 != 4 && n + 1 < WideInfo::kCounters) ImGui::SameLine(0, 18);
        }
    }

    section("Logging");
    if (begin_rows("log")) {
        const IniKey& clk = *ini_key("fefw", "clock_log");
        row(m, "Game clock log", When::Live, "A log line with the game clock's speed every this many seconds ([fefw] clock_log); 0 is off.");
        if (!env_locked(clk)) {
            int period = ck.period_s;
            if (islider(m, "##clk", &period, 0, 60, 5, period ? tr("every %d s") : tr("off"))) {
                set_clock_log(period);
                ini_put(m, clk, std::to_string(period));
            }
        }
        const IniKey& lvl = *ini_key("log", "level");
        row(m, "Log level", When::Live, "The lowest level written to the log ([log] level).");
        if (!env_locked(lvl)) {
            int idx = static_cast<int>(log_level());
            if (combo(m, "##lvl", &idx, kLevelNames, 5)) {
                log_set_level(static_cast<LogLevel>(idx));
                ini_put(m, lvl, kLevelVals[idx]);
            }
        }
        constexpr const char* kOnOff[] = {"Off", "On"};
        constexpr const char* kOnOffVals[] = {"0", "1"};
        ini_combo_row(m, *ini_key("gfx", "log_fps"), "Frame rate log", "One line a second with the presented frame rate and the present pass's GPU time ([gfx] log_fps).",
                      kOnOff, kOnOffVals, 2);
        ini_combo_row(m, *ini_key("play", "log_status"), "Play status log", "One line a second with play mode's input state ([play] log_status).", kOnOff,
                      kOnOffVals, 2);
        constexpr const char* kSum[] = {"Off", "Every 5 s", "Every 10 s (default)", "Every 30 s", "Every 60 s"};
        constexpr const char* kSumVals[] = {"0", "5", "10", "30", "60"};
        ini_combo_row(m, *ini_key("diag", "hitch_summary_s"), "Frame summary log", "Frames, mean and 1% low fps, worst frame ([diag] hitch_summary_s).", kSum,
                      kSumVals, 5);
        row(m, "Low latency timings", When::Restart, "One line of Reflex / Anti-Lag timings a second ([latency] log_timings in controls.ini).");
        bool lt = m.edit.extras.latency.log_timings;
        if (check(m, "##lt", &lt)) {
            m.edit.extras.latency.log_timings = lt;
            apply(host, m);
        }
        pending_note(lt != m.boot.extras.latency.log_timings, m.boot.extras.latency.log_timings ? tr("on") : tr("off"));
        end_rows();
    }
    ImGui::TextDisabled(tr("Log: %llu errors, %llu warnings so far"), static_cast<unsigned long long>(log_count(LogLevel::Error)),
                        static_cast<unsigned long long>(log_count(LogLevel::Warn)));
}

// ---- what waits for a restart -----------------------------------------------------------------------------------------------------------
std::string pending_list(Menu& m) {
    std::string s;
    auto add = [&](const char* what) { s += (s.empty() ? "" : ", ") + std::string(tr(what)); };
    for (const IniKey& k : kIni)
        if (ini_pending(m, k)) add(k.label);
    const play::Settings& e = m.edit;
    const play::Settings& b = m.boot;
    if (e.extras.latency.mode != b.extras.latency.mode) add("low latency");
    if (e.extras.latency.log_timings != b.extras.latency.log_timings) add("latency log");
    if (e.audio.device != b.audio.device) add("audio device");
    return s;
}

// ---- the quit prompt (the System menu's Quit Game, [fefw] system_menu_quit) ------------------------------------------------------------
// Asked for on the game's main thread (ObeliskChamber_sysmenu.cpp), shown by the overlay's next frames in place of the settings menu.
// A request that the overlay did not show within a second (the overlay could not open) is dropped, so a later F1 opens the settings.
std::atomic<int64_t> g_quit_asked_ms{0};
int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
bool g_quit_showing = false;
double g_quit_shown_at = 0;   // ImGui time the prompt opened: a press within 0.3 s of it is the A that chose Quit Game, not an answer

// true while the prompt is shown (the settings menu is not drawn this frame)
bool quit_prompt(gfx::Overlay& ov, bool opened) {
    const int64_t asked = g_quit_asked_ms.load(std::memory_order_acquire);
    if (opened) {
        g_quit_showing = asked && now_ms() - asked < 1000;   // a fresh request: this opening is the prompt's
        g_quit_shown_at = ImGui::GetTime();
    }
    const bool settled = ImGui::GetTime() - g_quit_shown_at > 0.3;
    g_quit_asked_ms.store(0, std::memory_order_release);
    if (!g_quit_showing) return false;
    auto close = [&] {
        g_quit_showing = false;
        ov.request_hide();
    };
    const bool back = ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false);
    if (back && settled) {
        close();
        return true;
    }
    const ImVec2 disp = ImGui::GetIO().DisplaySize;
    ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), disp, IM_COL32(0, 0, 0, 130));
    ImGui::SetNextWindowPos(ImVec2(disp.x * 0.5f, disp.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    if (opened) ImGui::SetNextWindowFocus();
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, px(10));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, px(5));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(28), px(22)));
    const ImGuiWindowFlags wf = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                                ImGuiWindowFlags_AlwaysAutoResize;
    if (ImGui::Begin("##fefw_quit_prompt", nullptr, wf)) {
        const char* ask = tr("Quit the game?");
        const char* note = tr("Progress since your last save will be lost.");
        const char* yes = tr("Yes");
        const char* no = tr("No");
        ImGui::TextColored(kAccent, "%s", ask);
        ImGui::Spacing();
        ImGui::TextDisabled("%s", note);
        ImGui::Spacing();
        ImGui::Spacing();
        const float bw = std::max(ImGui::CalcTextSize(yes).x, ImGui::CalcTextSize(no).x) + ImGui::GetStyle().FramePadding.x * 8;
        const float total = bw * 2 + ImGui::GetStyle().ItemSpacing.x;
        const float avail = std::max(ImGui::CalcTextSize(ask).x, ImGui::CalcTextSize(note).x);
        if (avail > total) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (avail - total) * 0.5f);
        if (ImGui::Button(yes, ImVec2(bw, 0)) && settled) {
            NXLOG_I(kTag, "quit prompt: Yes");
            play::exit_process(0, "pass", "quit from the System menu");   // the same exit as the F1 menu's Quit game
        }
        ImGui::SameLine();
        if (opened) {   // the cursor starts on No: a slip of A does not end the session
            ImGui::SetKeyboardFocusHere();
            ImGui::SetItemDefaultFocus();
        }
        if (ImGui::Button(no, ImVec2(bw, 0)) && settled) close();
    }
    ImGui::End();
    ImGui::PopStyleVar(3);
    return true;
}

}  // namespace

static bool menu_footer(play::UiHost& host, Menu& m, float help_h) {
    // Draw help without extending the window's content bounds. Long translations must not move the page or the buttons.
    ImGui::Separator();
    const auto& style = ImGui::GetStyle();
    const ImVec2 start = ImGui::GetCursorScreenPos();
    const float width = ImGui::GetContentRegionAvail().x;
    const float button_y = ImGui::GetWindowHeight() - style.WindowPadding.y - ImGui::GetFrameHeight();
    ImGui::SetCursorPosY(button_y);
    const ImVec2 bottom = ImGui::GetCursorScreenPos();
    const char* help = m.help.empty() ? tr("Changes apply at once and are saved. Rows marked restart apply when the game starts again.") : tr(m.help.c_str());
    auto* draw = ImGui::GetWindowDrawList();
    draw->PushClipRect(start, ImVec2(start.x + width, std::min(start.y + help_h, bottom.y)), true);
    draw->AddText(nullptr, 0.f, start, ImGui::GetColorU32(m.help.empty() ? ImGuiCol_TextDisabled : ImGuiCol_Text), help, nullptr, width);
    draw->PopClipRect();

    const char* close = tr("Close");
    const float bw = ImGui::CalcTextSize(close).x + ImGui::GetStyle().FramePadding.x * 6;
    // Quit game (#72): the same exit as the window's close button (settings saved, caches flushed, exit code 0). Two clicks, so a
    // slip on the way to Close does not end the session.
    static double quit_armed_until = 0;
    const bool quit_armed = ImGui::GetTime() < quit_armed_until;
    const char* quit_ask = tr("Click again to quit");
    const char* quit_idle = tr("Quit game");
    const float qw = std::max(ImGui::CalcTextSize(quit_ask).x, ImGui::CalcTextSize(quit_idle).x) + ImGui::GetStyle().FramePadding.x * 6;
    const float quit_x = ImGui::GetWindowWidth() - style.WindowPadding.x - bw - style.ItemSpacing.x - qw;
    ImGui::PushClipRect(bottom, ImVec2(ImGui::GetWindowPos().x + quit_x - style.ItemSpacing.x, bottom.y + ImGui::GetFrameHeight()), true);
    const std::string waits = pending_list(m);
    if (!m.notice.empty() && ImGui::GetTime() < m.notice_until) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(m.notice_err ? kRed : kGreen, "%s", m.notice.c_str());
    } else if (!waits.empty()) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(kOrange, tr("Restart the game to apply: %s"), waits.c_str());
    } else {
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled(tr("Saved to %s and %s"), config_file_path().c_str(), host.settings_path().c_str());
    }
    ImGui::PopClipRect();
    ImGui::SameLine(quit_x);
    const std::string quit_label = std::string(quit_armed ? quit_ask : quit_idle) + "###fefw_quit";
    if (ImGui::Button(quit_label.c_str(), ImVec2(qw, 0))) {
        if (quit_armed) play::exit_process(0, "pass", "quit from the F1 menu");
        quit_armed_until = ImGui::GetTime() + 4.0;
    }
    ImGui::SameLine(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - bw);
    return ImGui::Button(close, ImVec2(bw, 0));
}

void draw_footer_for_tests(const char* help, const char* notice) {
    Menu state;
    state.help = help;
    notify(state, notice);
    menu_footer(*play::ui_host(), state, ImGui::GetTextLineHeightWithSpacing() * 2.2f);
}

void menu_ask_quit() { g_quit_asked_ms.store(now_ms(), std::memory_order_release); }

int picture_count(PicturePage page) {
    return page == PicturePage::Hdr ? Preset - Output : page == PicturePage::Picture ? Count - Preset : page == PicturePage::None ? 0 : 1;
}

const char* picture_label(PicturePage page, int offset) {
    return offset >= 0 && offset < picture_count(page) ? adjustment_label(first_adjustment(page) + offset) : "";
}

bool menu_open_picture(PicturePage page, int offset) {
    if (offset < 0 || offset >= picture_count(page)) return false;
    return play::open_settings_menu(first_adjustment(page) + offset);
}

void draw_upscaler_for_tests() { upscaler_group(menu(), render_status::live_snapshot()); }

bool draw_picture_for_tests(PicturePage page, int& row) {
    Menu m;
    m.boot = m.edit = play::ui_host()->settings();
    m.adjustment = row < 0 ? first_adjustment(page) : row;
    const bool done = picture_strip(*play::ui_host(), m);
    row = m.adjustment;
    return done;
}

std::string pending_hdr_for_tests(const extras::HdrSettings& boot, const extras::HdrSettings& edit, bool draw) {
    Menu state;
    state.boot.extras.hdr = boot;
    state.edit.extras.hdr = edit;
    if (draw) hdr_group(*play::ui_host(), state);
    return pending_list(state);
}

// Either menu can edit a restart-only setting before the other has opened.
void menu_remember_start(play::UiHost& host) {
    static const bool loaded = [&host] {
        Menu& m = menu();
        m.boot = host.settings();
        for (const IniKey& k : kIni) ini_boot(m, k);
        return true;
    }();
    (void)loaded;
}

// ---- the window -------------------------------------------------------------------------------------------------------------------------
void settings_menu(play::UiHost& host, gfx::Overlay& ov) {
    static bool i18n_once = [] { nxrt::gfx::menu_i18n_init(); return true; }();
    (void)i18n_once;
    menu_remember_start(host);
    Menu& m = menu();

    const uint64_t opening = ov.opening();
    const bool opened = m.opening != opening;
    m.opening = opening;
    if (quit_prompt(ov, opened)) return;   // the System menu's Quit Game asked for the quit prompt
    if (opened) {   // the gamepad cursor starts on the first row of the page shown, so A and the d-pad work at once
        m.adjustment = ov.settings_selection();
        m.picture_font = nullptr;   // the previous overlay may have been destroyed
        m.from_options = m.preview = m.adjustment >= 0 && m.adjustment < Count;
        m.busy_last = false;
        m.focus_first = true;
        m.focus_tab = m.tab;
    }
    if (m.preview || !ImGui::IsAnyItemActive()) m.edit = host.settings();   // follow hotkeys too during a held preview arrow
    if (m.preview) {
        if (picture_strip(host, m)) {
            m.preview = false;
            if (m.from_options) ov.request_hide();
        }
        return;
    }
    const play::LiveStatus live = host.status();

    // B or Escape go back; with nothing open or held they close the menu
    const bool back = ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false);
    if (back && !m.busy_last && !opened) ov.request_hide();
    // L / R switch tabs (not while a widget is held: L / R then tweak its speed)
    if (!ImGui::IsAnyItemActive() && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup)) {
        int step = ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false) ? 1 : ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false) ? -1 : 0;
        if (step) {
            m.tab_request = (m.tab + step + kTabCount) % kTabCount;
            if (m.tab_request == kTabMods && !gfx::has_mod_panels()) m.tab_request = (m.tab_request + step + kTabCount) % kTabCount;
            m.focus_tab = m.tab_request;
            m.focus_first = true;
        }
    }

    // The game stays as it is behind the window (no dimming): the picture settings (HDR, filters) are judged while the menu is open. The
    // window can be moved: dragged with the mouse, or with the right stick; it keeps its place while the game runs (centred at first; a
    // new window size moves it back until 120 px of it are on screen).
    const ImVec2 disp = ImGui::GetIO().DisplaySize;
    const float w = std::min(disp.x - px(32), std::max(px(720), std::min(px(1180), disp.x * 0.86f)));
    const float h = std::min(disp.y - px(32), std::max(px(480), std::min(px(860), disp.y * 0.88f)));
    // Where the window is now: ImGui moves a window being dragged in NewFrame, before this runs, so its position is read here (setting the
    // position kept from the last frame instead put it back every frame, and a mouse drag did nothing).
    static bool placed = false;
    ImVec2 pos((disp.x - w) * 0.5f, (disp.y - h) * 0.5f);
    if (const ImGuiWindow* win = ImGui::FindWindowByName("##fefw_menu"); win && placed) pos = win->Pos;
    placed = true;
    const float keep = px(120);       // this much of the window stays on screen
    {
        float rx = 0.f, ry = 0.f;
        ov.menu_right_stick(&rx, &ry);
        auto curve = [](float v) { const float a = std::fabs(v); return a < 0.2f ? 0.f : (v < 0 ? -1.f : 1.f) * (a - 0.2f) / 0.8f * (a - 0.2f) / 0.8f; };
        const float speed = px(1400) * ImGui::GetIO().DeltaTime;   // pixels a frame at full tilt
        pos.x += curve(rx) * speed;
        pos.y -= curve(ry) * speed;   // stick up = +, the screen's y goes down
    }
    pos.x = std::clamp(pos.x, keep - w, disp.x - keep);
    pos.y = std::clamp(pos.y, 0.f, disp.y - keep);
    ImGui::SetNextWindowPos(pos, ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(w, h), ImGuiCond_Always);
    if (opened) ImGui::SetNextWindowFocus();
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, px(10));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, px(5));
    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(px(8), px(4)));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(18), px(14)));
    const ImGuiWindowFlags wf = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings;   // movable: dragged by any empty spot
    if (ImGui::Begin("##fefw_menu", nullptr, wf)) {
        ImGui::TextColored(kAccent, "%s", tr("Fire Emblem: Fortune's Weave"));
        ImGui::SameLine();
        ImGui::TextDisabled("%s", tr(" settings"));
        const char* hint = "L / R tabs   A select   B close   right stick or drag: move";
        ImGui::SameLine(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - ImGui::CalcTextSize(hint).x);
        ImGui::TextDisabled("%s", tr(hint));

        m.help.clear();
        const float help_h = ImGui::GetTextLineHeightWithSpacing() * 2.2f;
        const float bottom = help_h + ImGui::GetFrameHeightWithSpacing() + ImGui::GetStyle().ItemSpacing.y * 3;
        if (ImGui::BeginTabBar("##tabs", ImGuiTabBarFlags_NoTabListScrollingButtons | ImGuiTabBarFlags_FittingPolicyShrink)) {
            const bool mods_tab = gfx::has_mod_panels();   // the Mods tab only when a code mod added a panel
            for (int t = 0; t < kTabCount; ++t) {
                if (t == kTabMods && !mods_tab) continue;
                char label[48];
                std::snprintf(label, sizeof label, "  %s  ###tab%d", tr(kTabNames[t]), t);
                if (!ImGui::BeginTabItem(label, nullptr, m.tab_request == t ? ImGuiTabItemFlags_SetSelected : 0)) continue;
                m.tab = t;
                ImGui::BeginChild("##page", ImVec2(0, -bottom), ImGuiChildFlags_NavFlattened);
                ImGui::PushItemWidth(-FLT_MIN);
                switch (t) {
                    case kTabDisplay: display_page(host, m, live); break;
                    case kTabGraphics: graphics_page(host, m, ov); break;
                    case kTabFrameRate: framerate_page(host, m, live, ov); break;
                    case kTabAudio: audio_page(host, m); break;
                    case kTabControls: controls_page(host, m, live); break;
                    case kTabGame: game_page(host, m); break;
                    case kTabMods:   // the code mods' panels (mod API 5; EmblemWeave's 4): they apply at once, not with this menu's Save
                        ImGui::TextDisabled("%s", tr("Code mods' own settings. Changes apply at once."));
                        ImGui::Spacing();
                        ImGui::PushItemWidth(ImGui::GetContentRegionAvail().x * 0.55f);   // room for the sliders' labels
                        gfx::draw_mod_panels();
                        ImGui::PopItemWidth();
                        break;
                    case kTabExperimental: experimental_page(m); break;
                    case kTabDebug: debug_page(host, m, ov); break;
                }
                ImGui::PopItemWidth();
                ImGui::EndChild();
                ImGui::EndTabItem();
            }
            m.tab_request = -1;
            ImGui::EndTabBar();
        }

        if (menu_footer(host, m, help_h)) ov.request_hide();
    }
    ImGui::End();
    ImGui::PopStyleVar(4);
    m.busy_last = ImGui::IsAnyItemActive() || ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup);
    static const bool debug_nav = config_get_bool("menu", "debug_nav", false);   // [menu] debug_nav: log the gamepad cursor (test aid)
    if (debug_nav) {
        ImGuiContext& g = *GImGui;
        static ImGuiID last_nav = 1;
        static bool last_pop = false;
        const bool pop = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup);
        if (g.NavId != last_nav || pop != last_pop || opened)
            NXLOG_I(kTag, "nav: id %08x window %s cursor %d active %08x popup %d focus_first %d tab %d", g.NavId, g.NavWindow ? g.NavWindow->Name : "-",
                    g.NavCursorVisible ? 1 : 0, g.ActiveId, pop ? 1 : 0, m.focus_first ? 1 : 0, m.tab);
        last_nav = g.NavId;
        last_pop = pop;
    }
}

}  // namespace nxrt::games::ObeliskChamber
