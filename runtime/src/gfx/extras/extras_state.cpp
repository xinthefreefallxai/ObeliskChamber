// SPDX-License-Identifier: GPL-3.0-or-later
// Settings and runtime state of the display extras (include/nxrt/extras.h).
#include "nxrt/extras.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cctype>
#include <cstdio>
#include <mutex>

#include "nxrt/config.h"
#include "nxrt/game.h"
#include "nxrt/log.h"
#include "extras/hdr_math.h"

namespace nxrt::extras {
namespace {

std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool temporal_mode(UpscaleMode m) { return m == UpscaleMode::Fsr3 || m == UpscaleMode::Dlss || m == UpscaleMode::Dlaa || m == UpscaleMode::Xess; }

// The mode that runs: a game that upscales its own scene (game::Info::own_upscaler) takes no temporal [upscale] mode on top of it (the
// settings keep the word, so the file is written back unchanged). Logged once per mode.
UpscaleMode effective_mode(UpscaleMode m) {
    // Linux build: no vendor upscaler exists but the FidelityFX one (fsr4-vk), so the built-in TAAU is what runs for the others
    if (!vendor_upscalers_built() && temporal_mode(m) && !(m == UpscaleMode::Fsr3 && ffx_upscaler_built())) {
        static std::atomic<int> logged_vendor{-1};
        if (logged_vendor.exchange(static_cast<int>(m)) != static_cast<int>(m))
            NXLOG_I("extras", "[upscale] mode %s is not in this build (no vendor upscalers, NXRT_VENDOR_UPSCALERS=OFF): the built-in TAAU is used",
                    m == UpscaleMode::Fsr3 ? "fsr3" : m == UpscaleMode::Dlss ? "dlss" : m == UpscaleMode::Dlaa ? "dlaa" : "xess");
        return UpscaleMode::Off;
    }
    if (!temporal_mode(m) || !game::info().own_upscaler) return m;
    static std::atomic<int> logged{-1};
    if (logged.exchange(static_cast<int>(m)) != static_cast<int>(m))
        NXLOG_I("extras", "[upscale] mode %s is ignored: this game upscales its own scene ([dlss] upscaler answers its DLSS calls), so a second "
                          "temporal upscaler would only add work; FSR 1 and NIS still scale the picture to the window",
                m == UpscaleMode::Fsr3 ? "fsr3" : m == UpscaleMode::Dlss ? "dlss" : m == UpscaleMode::Dlaa ? "dlaa" : "xess");
    return UpscaleMode::Off;
}

std::mutex g_mu;
Settings g_settings;
bool g_settings_set = false;
std::atomic<int> g_upscale_mode{-1};          // -1: not read yet
std::atomic<float> g_upscale_sharp{0.8f};
std::atomic<int> g_dlss_preset{0};
std::atomic<int> g_scene_scale{100};
std::atomic<int> g_upscale_quality{static_cast<int>(UpscaleQuality::Quality)};
std::atomic<float> g_pic_contrast{1.0f}, g_pic_saturation{1.0f}, g_pic_black{0.0f}, g_pic_gamma{1.0f};
std::atomic<float> g_pic_exposure{0.0f}, g_pic_shadows{0.0f}, g_pic_highlights{0.0f}, g_pic_hl_sat{1.0f};
std::atomic<bool> g_pic_active{false}, g_pic_dither{false};
std::atomic<int> g_pic_cb{0};
std::atomic<float> g_pic_cb_strength{1.0f};

// The state is a handful of floats read by the render thread, the guest threads (hooks) and the UI. A seqlock keeps readers lock-free
// and consistent without a mutex on the hot path.
std::atomic<uint32_t> g_seq{0};
HdrState g_state;

}  // namespace

const char* output_kind_name(OutputKind k) {
    switch (k) {
        case OutputKind::Sdr8: return "sdr8";
        case OutputKind::Hdr10: return "hdr10";
        case OutputKind::ScRgb: return "scrgb";
    }
    return "?";
}

Settings settings_from_config() {
    Settings s;
    const std::string hm = lower(config_get_str("hdr", "mode", "auto"));
    s.hdr.mode = hm == "off" || hm == "0" || hm == "false" ? HdrMode::Off :
                 hm == "on" || hm == "1" || hm == "true" || hm == "native" || hm == "game" ? HdrMode::On : HdrMode::Auto;
    const std::string hf = lower(config_get_str("hdr", "format", "auto"));
    s.hdr.format = hf == "hdr10" ? HdrFormat::Hdr10 : hf == "scrgb" ? HdrFormat::ScRgb : HdrFormat::Auto;
    s.hdr.peak_nits = std::clamp(config_get_double("hdr", "peak_nits", 0.0), 0.0, 10000.0);
    if (s.hdr.peak_nits != 0 && s.hdr.peak_nits < 200) s.hdr.peak_nits = 200;
    s.hdr.paper_white_nits = std::clamp(config_get_double("hdr", "paper_white_nits", 0.0), 0.0, 500.0);
    if (s.hdr.paper_white_nits != 0 && s.hdr.paper_white_nits < 80) s.hdr.paper_white_nits = 80;
    s.hdr.highlight_boost = std::clamp(config_get_double("hdr", "highlight_boost", 1.0), 0.0, 2.0);
    s.hdr.gt_tonemap = config_get_bool("hdr", "gt_tonemap", false);
    s.hdr.native_highlights = config_get_bool("hdr", "native_highlights", true);
    s.hdr.ui_nits = std::clamp(config_get_double("hdr", "ui_nits", 0.0), 0.0, 500.0);
    if (s.hdr.ui_nits != 0 && s.hdr.ui_nits < 40) s.hdr.ui_nits = 40;
    {
        const std::string sg = lower(config_get_str("hdr", "sdr_gamma", "srgb"));
        char* end = nullptr;
        const double g = std::strtod(sg.c_str(), &end);
        const bool number = !sg.empty() && end && *end == '\0';
        s.hdr.sdr_gamma = sg == "srgb" || sg == "off" || !number || g == 0 ? 0.0 : std::clamp(g, 1.8, 2.6);   // not a number: the sRGB curve
    }
    s.hdr.gamut_expand = std::clamp(config_get_double("hdr", "gamut_expand", 0.0), 0.0, 1.0);

    const std::string um = lower(config_get_str("upscale", "mode", "off"));
    s.upscale.mode = um == "fsr1" || um == "spatial" ? UpscaleMode::Fsr1 : um == "fsr3" ? UpscaleMode::Fsr3 : um == "dlss" ? UpscaleMode::Dlss : um == "xess" ? UpscaleMode::Xess : um == "nis" ? UpscaleMode::Nis : um == "dlaa" ? UpscaleMode::Dlaa : UpscaleMode::Off;
    const std::string uq = lower(config_get_str("upscale", "quality", "quality"));
    s.upscale.quality = uq == "native" || uq == "nativeaa" || uq == "aa" ? UpscaleQuality::Native : uq == "balanced" ? UpscaleQuality::Balanced
                      : uq == "performance" ? UpscaleQuality::Performance : uq == "ultra_performance" || uq == "ultraperformance" ? UpscaleQuality::UltraPerformance
                      : uq == "custom" ? UpscaleQuality::Custom : UpscaleQuality::Quality;
    s.upscale.sharpness = std::clamp(config_get_double("upscale", "sharpness", 0.8), 0.0, 1.0);
    s.upscale.dlss_preset = std::max(0, dlss_preset_from_word(lower(config_get_str("upscale", "dlss_preset", "default"))));
    s.upscale.scene_scale = static_cast<int>(std::clamp<int64_t>(config_get_int("upscale", "scene_scale", 100), 25, 100));
    s.upscale.fsr_dll = config_get_str("upscale", "fsr_dll", "");
    s.upscale.dlss_dll = config_get_str("upscale", "dlss_dll", "");
    s.upscale.xess_dll = config_get_str("upscale", "xess_dll", "");
    s.upscale.frame_generation = config_get_bool("upscale", "frame_generation", false);

    const std::string lm = lower(config_get_str("latency", "mode", "off"));
    s.latency.mode = lm == "auto" ? LatencyMode::Auto : lm == "on" || lm == "1" || lm == "true" ? LatencyMode::On : lm == "boost" ? LatencyMode::Boost : LatencyMode::Off;
    s.latency.frames_ahead = static_cast<int>(std::clamp<int64_t>(config_get_int("latency", "frames_ahead", 1), -1, 3));
    s.latency.log_timings = config_get_bool("latency", "log_timings", false);

    // [picture]: a preset first, then any single key set next to it wins over the preset's value
    PictureSettings pic;
    picture_preset(lower(config_get_str("picture", "preset", "neutral")), &pic);
    pic.contrast = config_get_double("picture", "contrast", pic.contrast);
    pic.saturation = config_get_double("picture", "saturation", pic.saturation);
    pic.black = config_get_double("picture", "black", pic.black);
    pic.gamma = config_get_double("picture", "gamma", pic.gamma);
    pic.exposure = config_get_double("picture", "exposure", pic.exposure);
    pic.shadows = config_get_double("picture", "shadows", pic.shadows);
    pic.highlights = config_get_double("picture", "highlights", pic.highlights);
    pic.highlight_saturation = config_get_double("picture", "highlight_saturation", pic.highlight_saturation);
    pic.dither = config_get_bool("picture", "dither", pic.dither);
    pic.colour_blind = std::max(0, colour_blind_index(lower(config_get_str("picture", "colour_blind", "off"))));
    pic.colour_blind_strength = config_get_double("picture", "colour_blind_strength", pic.colour_blind_strength);
    s.picture = picture_clamped(pic);
    return s;
}

Settings settings() {
    std::lock_guard<std::mutex> lk(g_mu);
    if (!g_settings_set) {
        g_settings = settings_from_config();
        g_settings_set = true;
        g_upscale_mode.store(static_cast<int>(effective_mode(g_settings.upscale.mode)));
        g_upscale_sharp.store(static_cast<float>(g_settings.upscale.sharpness));
        g_dlss_preset.store(g_settings.upscale.dlss_preset);
        g_scene_scale.store(g_settings.upscale.scene_scale);
        g_upscale_quality.store(static_cast<int>(g_settings.upscale.quality));
        set_picture_live(g_settings.picture);
    }
    return g_settings;
}

void set_settings(const Settings& s) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_settings = s;
    g_settings_set = true;
    g_upscale_mode.store(static_cast<int>(effective_mode(s.upscale.mode)));
    g_upscale_sharp.store(static_cast<float>(s.upscale.sharpness));
    g_dlss_preset.store(s.upscale.dlss_preset);
    g_scene_scale.store(s.upscale.scene_scale);
    g_upscale_quality.store(static_cast<int>(s.upscale.quality));
    set_picture_live(s.picture);
}

PictureSettings picture_clamped(PictureSettings p) {
    p.contrast = std::clamp(p.contrast, 0.5, 1.5);
    p.saturation = std::clamp(p.saturation, 0.0, 2.0);
    p.black = std::clamp(p.black, -0.5, 0.25);
    p.gamma = std::clamp(p.gamma, 0.5, 2.0);
    p.exposure = std::clamp(p.exposure, -2.0, 2.0);
    p.shadows = std::clamp(p.shadows, -1.0, 1.0);
    p.highlights = std::clamp(p.highlights, -1.0, 1.0);
    p.highlight_saturation = std::clamp(p.highlight_saturation, 0.0, 2.0);
    p.colour_blind = std::clamp(p.colour_blind, 0, 3);
    p.colour_blind_strength = std::clamp(p.colour_blind_strength, 0.0, 1.0);
    return p;
}

void set_picture_live(const PictureSettings& in) {
    const PictureSettings p = picture_clamped(in);
    g_pic_contrast.store(static_cast<float>(p.contrast), std::memory_order_relaxed);
    g_pic_saturation.store(static_cast<float>(p.saturation), std::memory_order_relaxed);
    g_pic_black.store(static_cast<float>(p.black), std::memory_order_relaxed);
    g_pic_gamma.store(static_cast<float>(p.gamma), std::memory_order_relaxed);
    g_pic_exposure.store(static_cast<float>(p.exposure), std::memory_order_relaxed);
    g_pic_shadows.store(static_cast<float>(p.shadows), std::memory_order_relaxed);
    g_pic_highlights.store(static_cast<float>(p.highlights), std::memory_order_relaxed);
    g_pic_hl_sat.store(static_cast<float>(p.highlight_saturation), std::memory_order_relaxed);
    g_pic_dither.store(p.dither, std::memory_order_relaxed);
    g_pic_cb.store(p.colour_blind, std::memory_order_relaxed);
    g_pic_cb_strength.store(static_cast<float>(p.colour_blind_strength), std::memory_order_relaxed);
    g_pic_active.store(!p.neutral(), std::memory_order_release);
}

// A code mod's picture controls (nxp.render set_grade, services/mod_nxp_render.cpp): while set they take the place of the player's
// contrast, saturation, black level and gamma; the colour-blind filter stays the player's.
std::mutex g_mod_pic_mu;
bool g_mod_pic_active = false;
std::atomic<bool> g_mod_pic_any{false};   // g_mod_pic_active without the lock: picture_live() runs every frame
float g_mod_pic[4] = {1, 1, 0, 1};   // contrast, saturation, black, gamma

void set_mod_picture(bool active, float contrast, float saturation, float black, float gamma) {
    std::lock_guard<std::mutex> lk(g_mod_pic_mu);
    g_mod_pic_active = active;
    g_mod_pic_any.store(active, std::memory_order_release);
    g_mod_pic[0] = contrast;
    g_mod_pic[1] = saturation;
    g_mod_pic[2] = black;
    g_mod_pic[3] = gamma;
}

PictureLive picture_live() {
    upscale_mode();      // reads the settings once
    PictureLive l;
    l.active = g_pic_active.load(std::memory_order_acquire);
    l.dither = g_pic_dither.load(std::memory_order_relaxed);
    if (l.active) {
        l.contrast = g_pic_contrast.load(std::memory_order_relaxed);
        l.saturation = g_pic_saturation.load(std::memory_order_relaxed);
        l.black = g_pic_black.load(std::memory_order_relaxed);
        l.gamma = g_pic_gamma.load(std::memory_order_relaxed);
        l.exposure = g_pic_exposure.load(std::memory_order_relaxed);
        l.shadows = g_pic_shadows.load(std::memory_order_relaxed);
        l.highlights = g_pic_highlights.load(std::memory_order_relaxed);
        l.highlight_saturation = g_pic_hl_sat.load(std::memory_order_relaxed);
        l.colour_blind = g_pic_cb.load(std::memory_order_relaxed);
        l.colour_blind_strength = g_pic_cb_strength.load(std::memory_order_relaxed);
    }
    if (!g_mod_pic_any.load(std::memory_order_acquire)) return l;   // no mod grade: the player's picture as before, no lock
    std::lock_guard<std::mutex> lk(g_mod_pic_mu);
    if (g_mod_pic_active) {   // a mod's grade replaces the four colour controls; the player's tone controls stay
        l.contrast = g_mod_pic[0];
        l.saturation = g_mod_pic[1];
        l.black = g_mod_pic[2];
        l.gamma = g_mod_pic[3];
        l.active = true;
    }
    return l;
}

UpscaleMode upscale_mode() {
    int m = g_upscale_mode.load(std::memory_order_relaxed);
    if (m < 0) {
        settings();
        m = g_upscale_mode.load(std::memory_order_relaxed);
    }
    return static_cast<UpscaleMode>(m);
}

float upscale_sharpness() { return g_upscale_sharp.load(std::memory_order_relaxed); }
// A game with its own upscaler menu (Fortune's Weave: ObeliskChamber.ini [dlss] preset, F1 > Upscaler) decides the preset here; it wins over
// [upscale] dlss_preset.
std::atomic<int> g_dlss_preset_over{-2};      // -2: [dlss] preset not read yet, -1: none
int dlss_preset() {
    int o = g_dlss_preset_over.load(std::memory_order_relaxed);
    if (o == -2) {
        o = config_has("dlss", "preset") ? dlss_preset_from_word(lower(config_get_str("dlss", "preset", "default"))) : -1;
        g_dlss_preset_over.store(o);
    }
    return o >= 0 ? o : g_dlss_preset.load(std::memory_order_relaxed);
}
void set_dlss_preset_override(int preset) { g_dlss_preset_over.store(preset < 0 ? -1 : preset); }
int upscale_scene_scale() {
    upscale_mode();      // reads the settings once
    if (upscale_mode() == UpscaleMode::Dlaa) return 100;
    if (upscale_temporal()) {
        const int pct = quality_percent(upscale_quality());
        if (pct > 0) return pct;
    }
    return g_scene_scale.load(std::memory_order_relaxed);
}

UpscaleQuality upscale_quality() {
    upscale_mode();
    return static_cast<UpscaleQuality>(g_upscale_quality.load(std::memory_order_relaxed));
}

bool upscale_temporal() { return temporal_mode(upscale_mode()); }

int quality_percent(UpscaleQuality q) {
    switch (q) {
        case UpscaleQuality::Native: return 100;
        case UpscaleQuality::Quality: return 67;            // 1 / 1.5
        case UpscaleQuality::Balanced: return 59;           // 1 / 1.7
        case UpscaleQuality::Performance: return 50;        // 1 / 2
        case UpscaleQuality::UltraPerformance: return 33;   // 1 / 3
        case UpscaleQuality::Custom: return -1;
    }
    return -1;
}

HdrState hdr_state() {
    for (;;) {
        const uint32_t a = g_seq.load(std::memory_order_acquire);
        if (a & 1u) continue;
        const HdrState copy = g_state;
        std::atomic_thread_fence(std::memory_order_acquire);
        if (g_seq.load(std::memory_order_relaxed) == a) return copy;
    }
}

void hdr_set_state(const HdrState& s) {
    std::lock_guard<std::mutex> lk(g_mu);   // one writer at a time
    const uint32_t a = g_seq.load(std::memory_order_relaxed);
    g_seq.store(a + 1, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    g_state = s;
    g_seq.store(a + 2, std::memory_order_release);
}

namespace {
// Serialize read/modify/write updates from game metadata, live controls and the renderer.
std::mutex g_note_mu;
void resolve_levels(HdrState& hs) {
    if (!hs.scene_hdr && !hs.game_pq && hs.output == OutputKind::Sdr8) return;
    const Settings es = settings();
    const float old_peak = hs.peak_nits, old_white = hs.paper_white_nits;
    hdr_resolve_levels(es.hdr, hs.display_hdr, hs.display_peak_nits, hs.display_sdr_white_nits, &hs.paper_white_nits, &hs.peak_nits);
    hs.peak_ratio = hs.output == OutputKind::Sdr8 ? 1.0f : peak_ratio(hs.peak_nits, hs.paper_white_nits, static_cast<float>(es.hdr.highlight_boost));
    hs.ui_nits = static_cast<float>(es.hdr.ui_nits);
    if (old_peak != hs.peak_nits || old_white != hs.paper_white_nits) ++hs.metadata_serial;
}
}  // namespace

void hdr_refresh_levels() {
    std::lock_guard<std::mutex> lk(g_note_mu);
    HdrState hs = hdr_state();
    resolve_levels(hs);
    hdr_set_state(hs);
}

void hdr_set_output(HdrState hs) {
    std::lock_guard<std::mutex> lk(g_note_mu);
    const HdrState prev = hdr_state();
    hs.game_standard_nits = prev.game_standard_nits;
    hs.game_extended_nits = prev.game_extended_nits;
    hs.game_color_space = prev.game_color_space;
    hs.game_max_cll = prev.game_max_cll;
    hs.game_max_fall = prev.game_max_fall;
    hs.game_display_max_nits = prev.game_display_max_nits;
    hs.native_frame = hs.game_pq && prev.native_frame;
    hs.metadata_serial = prev.metadata_serial + 1;
    resolve_levels(hs);
    hdr_set_state(hs);
}

void hdr_request_sdr() {
    std::lock_guard<std::mutex> lk(g_note_mu);
    auto hs = hdr_state();
    hs.game_pq = false;
    hdr_set_state(hs);
}

void hdr_note_native_frame(bool pq) {
    // A ten-bit window also appears briefly during startup in SDR. Only the combination of an
    // HDR10 agreement with the game and a ten-bit frame is evidence of Native HDR.
    const auto current = hdr_state();
    if (current.native_frame == (pq && (current.game_pq || current.native_frame))) return;
    std::lock_guard<std::mutex> lk(g_note_mu);
    auto hs = hdr_state();
    hs.native_frame = pq && (hs.game_pq || hs.native_frame);
    hdr_set_state(hs);
    NXLOG_I("hdr", "Game window changed to %s", hs.native_frame ? "native HDR10" : "SDR");
}

namespace {
std::atomic<bool> g_ui_white_frame{false};   // hdr_set_ui_white_frame
}  // namespace

bool hdr_ui_split(const HdrState& hs) { return hs.scene_hdr && hs.output != OutputKind::Sdr8 && hs.ui_nits > 0; }

float hdr_scene_gain(const HdrState& hs) { return hdr_ui_split(hs) ? hs.paper_white_nits / hs.ui_nits : 1.0f; }

void hdr_set_ui_white_frame(bool on) { g_ui_white_frame.store(on, std::memory_order_relaxed); }

float hdr_output_white_nits(const HdrState& hs) {
    return hdr_ui_split(hs) && g_ui_white_frame.load(std::memory_order_relaxed) ? hs.ui_nits : hs.paper_white_nits;
}

bool hdr_mode_native() {
    // Called at the game's display poll. Avoid copying the full settings (including paths) every frame.
    std::lock_guard<std::mutex> lk(g_mu);
    return g_settings_set && (g_settings.hdr.mode == HdrMode::On ||
                              (g_settings.hdr.mode == HdrMode::Auto && g_state.game_pq));
}

namespace {
std::string g_native_logged;

const char* output_format_name(OutputKind k) {
    return k == OutputKind::Hdr10 ? "A2B10G10R10" : k == OutputKind::ScRgb ? "R16G16B16A16_SFLOAT" : "B8G8R8A8 (SDR)";
}
const char* output_space_name(OutputKind k) {
    return k == OutputKind::Hdr10 ? "HDR10_ST2084" : k == OutputKind::ScRgb ? "EXTENDED_SRGB_LINEAR" : "SRGB_NONLINEAR";
}

// After a declaration: levels, a metadata resend, and the one decision line (again only when what it says changes).
void after_note() {
    HdrState hs = hdr_state();
    resolve_levels(hs);
    hdr_set_state(hs);
    if (!hs.game_pq) return;
    char line[512];
    std::snprintf(line, sizeof line,
                  "HDR native: game path on (vi layer luminance standard %.0f, extended %.0f nits; NVN window colour space %d, content max %.0f), "
                  "format %s, colour space %s, peak %.0f nits, paper white %.0f nits",
                  hs.game_standard_nits, hs.game_extended_nits, hs.game_color_space, hs.game_max_cll, output_format_name(hs.output),
                  output_space_name(hs.output), hs.peak_nits, hs.paper_white_nits);
    if (hs.game_standard_nits <= 0 || hs.game_extended_nits <= 0) return;   // both layer ranges arrive back to back: one line for the pair
    if (g_native_logged == line) return;
    g_native_logged = line;
    NXLOG_I("hdr", "%s", line);
}
}  // namespace

void hdr_note_layer_luminance(bool extended, unsigned min_nits, unsigned max_nits) {
    std::lock_guard<std::mutex> lk(g_note_mu);
    HdrState hs = hdr_state();
    float& slot = extended ? hs.game_extended_nits : hs.game_standard_nits;
    const float v = static_cast<float>(max_nits);
    (void)min_nits;
    if (slot == v) return;
    slot = v;
    hs.metadata_serial++;
    hdr_set_state(hs);
    after_note();
}

void hdr_note_window_hdr(int color_space, const float* display, const float* content) {
    std::lock_guard<std::mutex> lk(g_note_mu);
    HdrState hs = hdr_state();
    if (color_space >= 0) hs.game_color_space = color_space;
    if (display) hs.game_display_max_nits = display[8];
    if (content) {
        hs.game_max_cll = content[0];
        hs.game_max_fall = content[1];
    }
    hs.metadata_serial++;
    hdr_set_state(hs);
    NXLOG_I("hdr", "NVN window HDR from the game: colour space %d, display max %.0f nits, content max CLL %.0f / FALL %.0f nits", hs.game_color_space,
            hs.game_display_max_nits, hs.game_max_cll, hs.game_max_fall);
    after_note();
}

void hdr_resolve_levels(const HdrSettings& s, bool display_hdr, float display_peak_nits, float display_sdr_white_nits, float* paper, float* peak) {
    float pw = static_cast<float>(s.paper_white_nits);
    if (pw <= 0) pw = display_hdr && display_sdr_white_nits >= 80.0f ? std::clamp(display_sdr_white_nits, 80.0f, 500.0f) : 203.0f;
    float pk = static_cast<float>(s.peak_nits);
    if (pk <= 0) pk = display_peak_nits >= 200.0f ? std::min(display_peak_nits, 10000.0f) : 1000.0f;
    pk = std::max(pk, pw);
    if (paper) *paper = pw;
    if (peak) *peak = pk;
}

std::string upscaler_word_for_build(const std::string& word) {
    if (vendor_upscalers_built()) return word;
    const std::string w = lower(word);
    const bool ffx = w == "fsr3" || w == "fsr" || (kFsr4Word && w == "fsr4");   // the FidelityFX upscaler: the fsr4-vk library on Linux
    if (ffx && ffx_upscaler_built()) return word;
    const bool vendor = ffx || w == "dlss" || w == "dlaa" || w == "xess" || w == "auto";
    if (!vendor) return word;
    static std::mutex mu;
    static std::string logged;   // the words already reported, '|'-separated
    {
        std::lock_guard<std::mutex> lk(mu);
        if (logged.find("|" + w + "|") == std::string::npos) {
            logged += "|" + w + "|";
            NXLOG_I("extras", "upscaler \"%s\" is not in this build (no vendor upscalers, NXRT_VENDOR_UPSCALERS=OFF): the built-in TAAU is used",
                    word.c_str());
        }
    }
    return "taau";
}

}  // namespace nxrt::extras
