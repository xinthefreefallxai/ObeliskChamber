// SPDX-License-Identifier: GPL-3.0-or-later
// Display extras (S14): HDR output, upscaling, frame generation and low-latency modes.
//
// Everything here is off by default except HDR "auto" (HDR is used when the display and Windows offer it). The settings are read once at
// start-up from the play-mode settings file (controls.ini, sections [hdr] [upscale] [latency]) with mpr.ini / environment overrides, and
// the live part can be changed from the F1 page. The pieces:
//
//   HDR       the game's scene pipeline is switched to float targets and a tone curve whose shoulder reaches the display's peak; the
//             present step encodes the result as HDR10 (ST 2084) or scRGB. See src/gfx/extras/hdr_*.
//   Upscale   a spatial pass, AMD FSR 1 or NVIDIA Image Scaling, in the present step (any internal resolution below the window size) or on
//             the HDR scene before the game's tone map. Temporal: FSR 3.1 (FidelityFX API, Vulkan DLLs loaded at run time) and DLSS / DLAA
//             (NVIDIA Streamline, loaded at run time) on the HDR scene before the tone map, with motion vectors made from depth and the
//             camera matrices and the game's own projection jitter (src/gfx/extras/temporal.h, docs/S14.md). XeSS through libxess.dll (temporal_xess.cpp).
//   Latency   NVIDIA Reflex (VK_NV_low_latency2) and AMD Anti-Lag 2 (VK_AMD_anti_lag) markers and sleeps around input sampling.
#pragma once
#include <cctype>
#include <cstdint>
#include <string>

#ifndef NXRT_VENDOR_UPSCALERS
#define NXRT_VENDOR_UPSCALERS 1   // a build that does not set it (cmake/gfx.cmake does) has the vendor upscalers, as Windows always had
#endif
#ifndef NXRT_FFX_UPSCALER
#define NXRT_FFX_UPSCALER NXRT_VENDOR_UPSCALERS   // the FidelityFX upscaler alone (Linux: the fsr4-vk library); follows the vendor set unless cmake says
#endif

namespace nxrt::extras {

// [dlss] upscaler = fsr4 is a Linux word (the fsr4-vk library runs FSR 4 there). Windows does not know it, as master: there it is an
// unknown word like any other, not FSR 3.
#ifdef _WIN32
constexpr bool kFsr4Word = false;
#else
constexpr bool kFsr4Word = true;
#endif

// ---- settings --------------------------------------------------------------------------------------------------------------------
// Auto: HDR when the display offers it. On: the HDR scene pipeline even without an HDR display (the runtime expands the game's SDR picture).
// Native: the game's own HDR picture, as on a Switch 2 with an HDR TV: with an HDR10 swapchain the display is reported to the game as HDR
// (nn::vi::QueryDisplayHdrStatus, QueryDisplayHdrPaperWhite), the game renders PQ-encoded BT.2020 and the present passes it through unchanged
// unless a [picture] control or the colour-blind filter is set (then decoded to nits, worked on, encoded again) (no HDR scene pipeline, no
// tone-map patch); the swapchain metadata carries the levels the game declares. Without HDR10 it behaves like On.
// (Before 0.3.0 Native was the HDR scene pipeline with the game's declared levels; "game" is read as Native too.)
enum class HdrMode : uint8_t { Off = 0, Auto, On, Native };
enum class HdrFormat : uint8_t { Auto = 0, Hdr10, ScRgb };     // swapchain flavour (Auto: HDR10 when offered, else scRGB)

struct HdrSettings {
    HdrMode mode = HdrMode::Auto;
    HdrFormat format = HdrFormat::Auto;
    double peak_nits = 0;            // 0 = the display's reported peak (1000 when it reports none), else 200..10000
    double paper_white_nits = 0;     // 0 = Windows' SDR content brightness when HDR is on there (203 otherwise), else 80..500
    double highlight_boost = 1.0;    // 0 = the game's SDR look up to its own white, 1 = highlights reach the peak (0 .. 2)
    // Fire Emblem Fortune's Weave's SDR tone map with its shoulder moved to the display's peak (spirv_hdr_tonemap_gt; by moistman7
    // in fefw-recomp, 8c190fc). Off by default: the HDR scene then shows the game's SDR picture at paper white, as before. Restart to apply.
    bool gt_tonemap = false;
    double sdr_gamma = 0;            // HDR output: the power the game's SDR range is shown with, like a TV (0 = the sRGB curve, else 1.8..2.6)
    // 0 = the UI's white is paper white (as before), else 40..500: the UI's own white; the 3D scene keeps paper white (by moistman7 in
    // fefw-recomp, 63667db)
    double ui_nits = 0;
    // 0 = the console's colours (the exact BT.709 -> BT.2020 conversion), up to 1: saturated colours partly re-read with DCI-P3 primaries
    // so they reach past BT.709 on a wide-gamut display; greys, skin and most of the UI stay. HDR output of the HDR scene only. Live.
    double gamut_expand = 0;
};

// Nis: NVIDIA Image Scaling v1.0.3 (spatial, any GPU). Fsr3, Dlss, Dlaa, Xess: temporal (Dlaa = DLSS at the input size).
enum class UpscaleMode : uint8_t { Off = 0, Fsr1, Fsr3, Dlss, Xess, Nis, Dlaa };
// Temporal quality preset: the input scale per side (native 1, quality 1/1.5, balanced 1/1.7, performance 1/2, ultra performance 1/3); Custom
// keeps scene_scale. The scale only takes effect where the game renders the scene below its output (scene_scale); otherwise the temporal
// upscalers run at the input size (native anti-aliasing).
enum class UpscaleQuality : uint8_t { Native = 0, Quality, Balanced, Performance, UltraPerformance, Custom };
struct UpscaleSettings {
    UpscaleMode mode = UpscaleMode::Off;
    UpscaleQuality quality = UpscaleQuality::Quality;
    double sharpness = 0.8;          // 0 .. 1 (FSR 1 RCAS or the NIS sharpening; 1 = sharpest)
    int dlss_preset = 0;             // DLSS model preset: 0 = the DLSS library's default, else the preset letter's number (E 5, F 6, J 10, K 11, L 12, M 13)
    int scene_scale = 100;           // 25 .. 100: percent of the output size the 3D scene is rendered at (the game's own dynamic-resolution path; HUD and post stay native)
    std::string fsr_dll;             // FidelityFX API DLL for FSR 3 (amd_fidelityfx_loader_vk.dll or amd_fidelityfx_vk.dll; empty: next to the exe)
    std::string dlss_dll;            // folder (or sl.interposer.dll path) of the Streamline + DLSS DLLs (empty: next to the exe)
    std::string xess_dll;            // libxess.dll the player supplies (empty: not used)
    bool frame_generation = false;   // FSR 3 frame interpolation (needs the FSR 3 mode)
};

enum class LatencyMode : uint8_t { Off = 0, Auto, On, Boost };   // Auto: whichever of Reflex / Anti-Lag 2 the GPU has; Boost: Reflex boost
struct LatencySettings {
    LatencyMode mode = LatencyMode::Off;
    int frames_ahead = 1;            // with the mode on: simulation of a frame waits until at most this many earlier frames are still unpresented (0 .. 3; -1 = no wait)
    bool log_timings = false;        // log one line of timings per second
};

// Picture controls applied in the present step (the output pass). The tone controls (exposure, shadows, highlights, highlight saturation) work
// first, on linear light; then black level, contrast, saturation and gamma on the display-encoded picture. In SDR, the HDR scene and the game's
// own HDR picture ([hdr] mode = native) alike. All neutral: the present step is left exactly as it is (the pass is skipped).
// The controls act on the whole finished picture, so the UI moves with them.
struct PictureSettings {
    double contrast = 1.0;     // 0.5 .. 1.5, around mid grey (0.5 of the encoded signal)
    double saturation = 1.0;   // 0 .. 2 (0 = grey)
    double black = 0.0;        // -0.5 .. 0.25: below 0 pulls the blacks down (the signal at -black becomes black), above 0 lifts them; white stays
    double gamma = 1.0;        // 0.5 .. 2: mid-tone brightness (signal^(1/gamma)); above 1 brightens
    // Tone controls on linear light (the output pass's tone(); gen_extras_shaders.py). Brightening past white (SDR) or the peak (HDR) rolls off
    // instead of clipping.
    double exposure = 0.0;     // -2 .. 2 stops: a plain gain
    double shadows = 0.0;      // -1 .. 1: up to a stop darker / brighter below mid grey, most in the deepest shadows; black stays black
    double highlights = 0.0;   // -1 .. 1: up to a stop darker / brighter above mid grey, most from white up
    double highlight_saturation = 1.0;   // 0 .. 2: colour of the bright tones (from a quarter of white up); 0 = white, 1 = the game's own
    // Dither the output by one code value of the swapchain (8-bit SDR, 10-bit HDR10) to break up banding. Only where the colours were
    // worked on (the HDR scene, or any control set); a plain copy of the game's 8-bit picture has nothing to dither.
    bool dither = false;
    // Colour-blind filter ([picture] colour_blind, accessibility): 0 off, 1 protanopia, 2 deuteranopia, 3 tritanopia. Daltonization: the
    // colour differences the player cannot see are moved into ones they can (Fidaner, Lin and Ozguven, "Analysis of Color Blindness", 2005).
    int colour_blind = 0;
    double colour_blind_strength = 1.0;   // 0 .. 1 ([picture] colour_blind_strength)
    bool tone_neutral() const { return exposure == 0.0 && shadows == 0.0 && highlights == 0.0 && highlight_saturation == 1.0; }
    bool controls_neutral() const { return contrast == 1.0 && saturation == 1.0 && black == 0.0 && gamma == 1.0 && tone_neutral(); }   // what a preset sets
    bool neutral() const { return controls_neutral() && colour_blind == 0; }   // nothing to apply (dither alone works on nothing)
};
// The named presets ([picture] preset): "neutral" and "vivid". False for any other name (*out unchanged).
inline bool picture_preset(const std::string& name, PictureSettings* out) {   // inline: the launcher's settings code uses it without nxrt_gfx
    // A preset sets the colour and tone controls only: the colour-blind filter (accessibility) and dither are kept.
    const int cb = out->colour_blind;
    const double cbs = out->colour_blind_strength;
    const bool dither = out->dither;
    if (name == "neutral" || name == "off" || name.empty()) {
        *out = PictureSettings{};
        out->colour_blind = cb, out->colour_blind_strength = cbs, out->dither = dither;
        return true;
    }
    if (name == "vivid") {   // a modest push against the game's hazy look
        *out = PictureSettings{};
        out->colour_blind = cb, out->colour_blind_strength = cbs, out->dither = dither;
        out->contrast = 1.10;
        out->saturation = 1.15;
        out->black = -0.03;
        return true;
    }
    return false;
}
PictureSettings picture_clamped(PictureSettings p);
// [picture] colour_blind words: off, protanopia, deuteranopia, tritanopia (index = PictureSettings::colour_blind). -1 for another word.
inline int colour_blind_index(const std::string& w) {
    if (w == "off" || w == "0" || w.empty()) return 0;
    if (w == "protanopia" || w == "protan") return 1;
    if (w == "deuteranopia" || w == "deutan") return 2;
    if (w == "tritanopia" || w == "tritan") return 3;
    return -1;
}
inline const char* colour_blind_word(int i) {
    static const char* const k[] = {"off", "protanopia", "deuteranopia", "tritanopia"};
    return i >= 0 && i < 4 ? k[i] : "off";
}

struct Settings {
    HdrSettings hdr;
    UpscaleSettings upscale;
    LatencySettings latency;
    PictureSettings picture;
};

// Reads [hdr] [upscale] [latency] from the nxrt configuration (mpr.ini, environment NXRT_HDR_MODE ...). Never fails.
Settings settings_from_config();
// The settings in force (set once by play mode / the boot code from the file; the live fields change from the F1 page).
Settings settings();
void set_settings(const Settings& s);
// Lock-free reads of the live upscale fields (the render thread asks every frame).
UpscaleMode upscale_mode();

// The vendor upscalers (FSR 3/4, XeSS, DLSS/DLAA) and FSR 3 / DLSS frame generation exist only in a build with NXRT_VENDOR_UPSCALERS (Windows
// default; off on Linux). Without them every use of one falls back to the built-in TAAU.
constexpr bool vendor_upscalers_built() { return NXRT_VENDOR_UPSCALERS != 0; }
// The AMD FidelityFX upscaler (temporal_ffx.cpp, FSR 3 / FSR 4) is in the build: with the vendor upscalers (Windows), or alone on Linux, where it
// loads the user-supplied fsr4-vk library. [dlss] upscaler fsr3 / fsr / fsr4 (Linux only: kFsr4Word) and [upscale] mode fsr3 are the same
// upscaler.
constexpr bool ffx_upscaler_built() { return NXRT_FFX_UPSCALER != 0; }
// An upscaler word of [dlss] upscaler ("taau", "bilinear", "fsr3", "dlss", "xess", "auto", ...) as this build can run it: unchanged when the
// vendor upscalers are built or the word is a built-in one; otherwise "taau" for a vendor word and for "auto" (which would pick a vendor
// one), with one log line per word. The back end (nvn) reads [dlss] upscaler through this.
std::string upscaler_word_for_build(const std::string& word);
float upscale_sharpness();
int dlss_preset();                 // the DLSS model preset in use (0 = default): a game's own choice ([dlss] preset, set_dlss_preset_override) or [upscale] dlss_preset
void set_dlss_preset_override(int preset);   // -1: none
// The presets a current DLSS library still has: E and F (the older convolutional models, the lightest), J and K (transformer), L and M
// (second transformer generation). The other letters fall back to the default inside DLSS. Inline: the launcher's settings code
// (play_config.cpp, linked into mpr_launcher without the graphics library) uses them too.
inline int dlss_preset_from_word(const std::string& w) {   // "default", "e" .. "m"; -1 when unknown
    if (w.empty() || w == "default" || w == "auto" || w == "0") return 0;
    if (w.size() == 1) {
        const char c = static_cast<char>(std::tolower(static_cast<unsigned char>(w[0])));
        if (c == 'e' || c == 'f' || (c >= 'j' && c <= 'm')) return c - 'a' + 1;
    }
    return -1;
}
inline const char* dlss_preset_word(int preset) {
    switch (preset) {
        case 5: return "e";
        case 6: return "f";
        case 10: return "j";
        case 11: return "k";
        case 12: return "l";
        case 13: return "m";
        default: return "default";
    }
}
int upscale_scene_scale();          // percent, 100 = off (a temporal mode with a quality preset other than Custom: the preset's percent)
UpscaleQuality upscale_quality();
bool upscale_temporal();            // the mode is FSR 3, DLSS, DLAA or XeSS
int quality_percent(UpscaleQuality q);   // the preset's input scale per side in percent (Custom: -1)
// The game's own projection jitter as its TAA code last stored it (NDC units, the previous frame's; pkp_taa.cpp), for the log only.
void temporal_note_game_jitter(float x_ndc, float y_ndc);
// The picture controls in force for the present step (lock-free; the F1 page's sliders change them live before Apply and save).
struct PictureLive {
    float contrast = 1, saturation = 1, black = 0, gamma = 1;
    float exposure = 0, shadows = 0, highlights = 0, highlight_saturation = 1;
    int colour_blind = 0;            // PictureSettings::colour_blind
    float colour_blind_strength = 1;
    bool active = false;             // false: all neutral, the present step skips the adjustment
    bool dither = false;             // PictureSettings::dither (read also when not active)
};
PictureLive picture_live();
void set_picture_live(const PictureSettings& p);   // only the live copy; set_settings() also sets it
// A code mod's picture controls (nxp.render): while active they replace the player's contrast, saturation, black level and gamma in
// picture_live() (the colour-blind filter stays the player's); inactive gives the player's back. Any thread.
void set_mod_picture(bool active, float contrast, float saturation, float black, float gamma);

// ---- HDR runtime state ---------------------------------------------------------------------------------------------------------
enum class OutputKind : uint8_t { Sdr8 = 0, Hdr10, ScRgb };
const char* output_kind_name(OutputKind k);

struct HdrState {
    bool scene_hdr = false;          // the game runs the HDR scene pipeline: float window / post targets, patched tone-map shader and curve
    OutputKind output = OutputKind::Sdr8;   // what the swapchain carries
    float paper_white_nits = 203;
    float peak_nits = 1000;
    float peak_ratio = 1;            // asymptote of the extended shoulder, in paper-white units (1 = the game's own SDR curve)
    float ui_nits = 0;               // [hdr] ui_nits: 0 = off (the UI's white is paper white); else the UI's white (hdr_ui_split)
    bool display_hdr = false;        // Windows reports HDR on for the monitor (informational)
    float display_peak_nits = 0;
    float display_sdr_white_nits = 80;
    // What the game declares about its own output (0 / -1: not declared). Used by HdrMode::Native (the swapchain metadata).
    float game_standard_nits = 0;    // nn::vi::SetLayerNextHdrStandardContentLuminanceRangeMetadata: the SDR-graded (paper white) range's maximum
    float game_extended_nits = 0;    // nn::vi::SetLayerNextHdrExtendedContentLuminanceRangeMetadata: the content's highlight maximum
    int game_color_space = -1;       // nvnWindowBuilderSetColorSpace value (NVN2 enum, raw)
    float game_max_cll = 0, game_max_fall = 0;   // nvnWindow(Builder)SetHdrContentMetadata
    float game_display_max_nits = 0; // nvnWindow(Builder)SetHdrDisplayMetadata maximum luminance
    uint32_t metadata_serial = 0;    // bumped whenever the swapchain's HDR metadata should be sent again
    bool game_pq = false;            // HdrMode::Native with an HDR10 swapchain: the game renders PQ itself, the present passes it through
};
// Readable from any thread (a copy of a snapshot behind a lock-free sequence).
HdrState hdr_state();
void hdr_set_state(const HdrState& s);
inline bool hdr_scene_active() { return hdr_state().scene_hdr; }

// Recomputes paper white, peak and the peak ratio from settings() and the display numbers kept in the state (after a live settings change).
// The swapchain's output kind and scene_hdr never change here (they are decided when the renderer is created).
void hdr_refresh_levels();

// The game's declarations (HdrMode::Native). Thread-safe; each call refreshes the swapchain metadata and logs the native decision once.
void hdr_note_layer_luminance(bool extended, unsigned min_nits, unsigned max_nits);
// color_space: the NVN2 value (-1 = not set); display: 10 floats (red, green, blue, white x/y, max, min luminance) or null; content: max CLL, max FALL or null.
void hdr_note_window_hdr(int color_space, const float* display, const float* content);
bool hdr_mode_native();
// HdrMode::Native is in effect: an HDR10 swapchain, and the game is told the display is HDR (core/switch2.cpp).
inline bool hdr_game_pq() { const HdrState s = hdr_state(); return s.game_pq && s.output == OutputKind::Hdr10; }

// UI brightness ([hdr] ui_nits; by moistman7 in fefw-recomp). The output pass maps 1.0 of the window texture to ui_nits, and the scene's
// last pass before the UI (the first draw after the HDR tone-map draw into a target of the window's kind, or the tone-map draw itself when it
// writes there) multiplies its colour by hdr_scene_gain, so the 3D scene keeps paper white.
// hdr_ui_split: ui_nits is set, the HDR scene runs and the swapchain carries HDR (the setting does nothing on an SDR swapchain).
bool hdr_ui_split(const HdrState& hs);
float hdr_scene_gain(const HdrState& hs);   // paper_white_nits / ui_nits; 1 when hdr_ui_split is false
// The replay's verdict for the frame being presented (render thread, once per game present): true when its scene got the gain, or when it
// drew no 3D scene at all (a 2D screen, which is all UI). hdr_output_white_nits is ui_nits only for such a frame and paper white otherwise,
// so a frame whose scene missed the gain is never brightened. The output pass and the engine overlay both read it.
void hdr_set_ui_white_frame(bool on);
float hdr_output_white_nits(const HdrState& hs);

// Resolves the numbers the settings leave at 0 ("auto") against what the display reports.
void hdr_resolve_levels(const HdrSettings& s, bool display_hdr, float display_peak_nits, float display_sdr_white_nits, float* paper, float* peak);

}  // namespace nxrt::extras
