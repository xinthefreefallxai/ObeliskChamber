// SPDX-License-Identifier: GPL-3.0-or-later
// DLSS 5 (NVIDIA's neural rendering, nvn_dlss_nr.h): its settings, when an edit of them reaches the model, and why it does not run. No GPU
// and no Windows here, so the tests (tests/test_dlss_nr_settings.cpp) read the same rules.
// Ported from Longshot (MagicBeanDev, GPL-3.0-or-later): gpu/vk/dlss_nr_settings.h and dlss_nr_support.h, with its default values.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace nxrt::nvn::be::dlss_nr {

// NaN or a word that did not parse takes the default.
inline float held(double v, double lo, double hi, double def) { return static_cast<float>(std::isfinite(v) ? std::clamp(v, lo, hi) : def); }

// What the model is made with: a change makes it again (Edits).
struct Model {
    float intensity = 1.62f, structure = 1.22f, tone = 1.14f;   // 0..2, NVIDIA's own default is 1
    float skin = 0.74f;                                         // 0..2; -1 follows the local structure
    int style = 2;                                              // 0 Standard, 1 Natural, 2 Cinematic
    int preset = 2;                                             // NVIDIA's render preset hint, 0..3
    bool skin_mask = true;                                      // the model finds skin by itself
    int scale = 65;                                             // the size it works at, percent of the picture per side
    bool operator==(const Model&) const = default;
    Model clamped() const {
        Model m;
        m.intensity = held(intensity, 0, 2, 1.62);
        m.structure = held(structure, 0, 2, 1.22);
        m.tone = held(tone, 0, 2, 1.14);
        m.skin = skin < 0 ? -1.0f : held(skin, 0, 2, 0.74);
        m.style = std::clamp(style, 0, 2);
        m.preset = std::clamp(preset, 0, 3);
        m.skin_mask = skin_mask;
        m.scale = std::clamp(scale, 25, 100);
        return m;
    }
};

// How the model's picture is put onto the upscaler's: read every frame.
struct Blend {
    float detail = 1.64f;     // 0 the upscaler's picture, 1 the model's, above 1 further still
    float color = 1.26f;      // 0 the game's own colour at the model's light, 1 the model's colour, above 1 more saturated
    float guard = 1.7f;       // the most a pixel's light may change, as a factor (both ways)
    float exposure = 0.0f;    // stops added to the picture the model sees (not to the picture shown)
    Blend clamped() const {
        Blend b;
        b.detail = held(detail, 0, 2, 1.64);
        b.color = held(color, 0, 2, 1.26);
        b.guard = held(guard, 1, 4, 1.7);
        b.exposure = held(exposure, -4, 4, 0);
        return b;
    }
};

struct Settings {
    bool on = false;
    Model model;
    Blend blend;
};

// The model's working size on one side: a percent of the picture's, a multiple of 8, at least 8 and at most the picture.
inline uint32_t extent(uint32_t full, int scale) {
    scale = std::clamp(scale, 25, 100);
    if (scale == 100) return full;
    return std::min(full, std::max(8u, ((full * static_cast<uint32_t>(scale) / 100u) + 7u) & ~7u));
}

// Edits are gathered before the model is made again (a short stall): once they have held still for 350 ms, and at least 2 s after the last
// time it was made.
struct Edits {
    Model pending, applied;
    int64_t changed_ms = 0, applied_ms = -2000;
    // `wanted` differs from what the model was made with, and it is time to make it again
    bool due(const Model& wanted, int64_t now) {
        const Model w = wanted.clamped();
        if (!(pending == w)) pending = w, changed_ms = now;
        return !(applied == w) && now - changed_ms >= 350 && now - applied_ms >= 2000;
    }
    void made(const Model& m, int64_t now) {
        pending = applied = m.clamped();
        changed_ms = applied_ms = now;
    }
};

// Why DLSS 5 does not run.
enum class Issue {
    None, Checking, NeedsDlss, NoFile, NotSigned, WrongGpu, NoNgx, NoFeature, NeedsDriver, GpuRefused, Unavailable, OutOfMemory, UpscalerFailed, Failed
};
// NVIDIA's result codes (the public NGX SDK's nvsdk_ngx_defs.h).
constexpr uint32_t kNgxSuccess = 0x1, kNgxFail = 0xBAD00000u;
constexpr uint32_t kNgxNotSupported = kNgxFail | 1, kNgxOutOfDate = kNgxFail | 12, kNgxOutOfMemory = kNgxFail | 13;
inline bool ngx_failed(uint32_t r) { return (r & 0xFFF00000u) == kNgxFail; }

// NGX's answer about the feature (its DLSSNR.* capability parameters).
inline Issue capability(bool queried, bool available, uint32_t init_result, bool needs_driver) {
    if (needs_driver || init_result == kNgxOutOfDate) return Issue::NeedsDriver;
    if (init_result == kNgxNotSupported) return Issue::GpuRefused;
    if (!queried || !available) return Issue::Unavailable;
    return Issue::None;
}
inline Issue failure(uint32_t result) {
    return result == kNgxOutOfMemory ? Issue::OutOfMemory : result == kNgxNotSupported ? Issue::GpuRefused : result == kNgxOutOfDate ? Issue::NeedsDriver : Issue::Failed;
}

// NVIDIA's own file runs on RTX 50 (Blackwell) cards only. Their PCI device ids start at 0x2B00; RTX 40 and older cards are below.
inline bool gpu_may_run(uint32_t vendor, uint32_t device) { return vendor == 0x10DE && device >= 0x2B00; }

// The menu's line (F1 > Graphics).
inline const char* message(Issue i) {
    switch (i) {
        case Issue::Checking: return "DLSS 5: checking NVIDIA's file.";
        case Issue::NeedsDlss: return "DLSS 5 needs DLSS as the upscaler, running since the game started.";
        case Issue::NoFile: return "DLSS 5 is off: nvngx_dlssnr.dll is not in the DLSS folder.";
        case Issue::NotSigned: return "DLSS 5 is off: Windows could not confirm NVIDIA's signature on nvngx_dlssnr.dll. It has to be NVIDIA's unchanged file.";
        case Issue::WrongGpu: return "DLSS 5 is off: it needs a GeForce RTX 50 card.";
        case Issue::NoNgx: return "DLSS 5 is off: NVIDIA's driver does not offer what it needs. Update the driver.";
        case Issue::NoFeature: return "DLSS 5 is off: this driver works differently from the ones known. The log says how.";
        case Issue::NeedsDriver: return "DLSS 5 is off: NVIDIA says it needs a newer driver.";
        case Issue::GpuRefused: return "DLSS 5 is off: NVIDIA says this GPU and driver cannot run it.";
        case Issue::Unavailable: return "DLSS 5 is off: NVIDIA's driver could not start it. Restart the game if the file was just added.";
        case Issue::OutOfMemory: return "DLSS 5 stopped: not enough video memory. Lower its resolution, then turn it off and on.";
        case Issue::UpscalerFailed: return "DLSS 5 stopped because DLSS failed, most often for lack of video memory. Lower its resolution, then turn it off and on.";
        case Issue::Failed: return "DLSS 5 stopped after an error (see the log). Turn it off and on to try again.";
        default: return "";
    }
}

}  // namespace nxrt::nvn::be::dlss_nr
