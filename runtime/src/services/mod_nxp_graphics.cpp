// SPDX-License-Identifier: GPL-3.0-or-later
// nxp.graphics v1: read-only graphics capability, presentation state and frame
// timing. Contract in nxrt/mod_nxp.h and Trinity's include/nxp/nxp.h.
//
// The table reports values the runtime already owns (the live picture/upscale/HDR
// settings and the presented-frame timing ring). No device, image, queue or
// shader handle crosses it, and no call waits on the GPU.
// Ported from EmblemWeave (github.com/XiONDiGiTaL/EmblemWeave, commit 2edf96c, GPL-3.0-or-later) by XiØN; adapted to this runtime.
#include "nxrt/mod_nxp.h"
#include "nxrt/render_status.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

#include "nxrt/extras.h"
#include "nxrt/gauge.h"

namespace nxrt::nxmod::nxp {
namespace {

constexpr uint32_t kCapabilities =
    kGraphicsCapPostfx | kGraphicsCapSharpen | kGraphicsCapUpscaleSpatial | kGraphicsCapUpscaleTemporal |
    kGraphicsCapFramegen | kGraphicsCapHdr | kGraphicsCapDiagnostics | kGraphicsCapFrameStats;

std::mutex g_bind_mu;
GraphicsFrameSink g_frame_sink;
bool g_renderer_bound = false;
GraphicsTable g_table{};

void copy_word(char (&dst)[24], const char* src) {
    if (!src) {
        dst[0] = '\0';
        return;
    }
    std::snprintf(dst, sizeof(dst), "%s", src);
}

const char* upscale_word(extras::UpscaleMode mode) {
    switch (mode) {
        case extras::UpscaleMode::Off: return "off";
        case extras::UpscaleMode::Fsr1: return "fsr1";
        case extras::UpscaleMode::Fsr3: return "fsr3";
        case extras::UpscaleMode::Dlss: return "dlss";
        case extras::UpscaleMode::Xess: return "xess";
        case extras::UpscaleMode::Nis: return "nis";
        case extras::UpscaleMode::Dlaa: return "dlaa";
    }
    return "unknown";
}

GraphicsFrame current_frame() {
    GraphicsFrameSink sink;
    {
        std::lock_guard<std::mutex> lk(g_bind_mu);
        sink = g_frame_sink;
    }
    if (!sink) return {};
    return sink();
}

uint32_t output_word(extras::OutputKind kind) {
    switch (kind) {
        case extras::OutputKind::Sdr8: return kGraphicsOutputSdr8;
        case extras::OutputKind::Hdr10: return kGraphicsOutputHdr10;
        case extras::OutputKind::ScRgb: return kGraphicsOutputScrgb;
    }
    return kGraphicsOutputUnknown;
}

}  // namespace

uint32_t graphics_capabilities() { return kCapabilities; }

int graphics_info(GraphicsInfo* out) {
    if (!out || out->version != kVersion || out->size < kGraphicsInfoSize) return 0;

    const extras::Settings settings = extras::settings();
    const extras::HdrState hdr = extras::hdr_state();
    const extras::PictureLive live = extras::picture_live();
    const extras::UpscaleMode mode = extras::upscale_mode();
    const GraphicsFrame frame = current_frame();

    GraphicsInfo info{};
    info.size = kGraphicsInfoSize;
    info.version = kVersion;
    info.capabilities = kCapabilities;
    info.output = output_word(hdr.output);
    info.depth_format = kGraphicsDepthUnknown;
    if (frame.known) {
        info.width = frame.width;
        info.height = frame.height;
        info.output = frame.output;
    }
    info.samples = 0;   // no public sample count; 0 means unknown
    info.paper_white_nits = hdr.paper_white_nits;
    info.peak_nits = hdr.peak_nits;
    {
        std::lock_guard<std::mutex> lk(g_bind_mu);
        copy_word(info.renderer, g_renderer_bound ? "vulkan" : "none");
    }
    copy_word(info.upscaler, upscale_word(mode));
    // Frame generation as the backend last reported it (render_status: DLSS-G or FSR 3), on once it is set up and switching on;
    // never proof that interpolated frames are being produced at this moment.
    const render_status::Snapshot rs = render_status::snapshot();
    const bool framegen_on = rs.fg == render_status::FrameGen::Ready || rs.fg == render_status::FrameGen::Generating ||
                             rs.fg == render_status::FrameGen::Paused;
    copy_word(info.frame_generation, !framegen_on ? "off" : rs.fg_dlss ? "dlss-g" : rs.fg_ffx ? "fsr3" : "on");

    // This runtime's present-step adjustments are the picture controls and the colour-blind filter ([picture]); there are no
    // named effects beyond the colour-blind filter.
    const bool effect = live.active && live.colour_blind != 0;
    copy_word(info.postfx_effect, effect ? "colour-blind" : live.active ? "picture" : "none");

    uint32_t flags = 0;
    if (live.active) flags |= kGraphicsFlagPostfxActive;
    // sharpening runs with the spatial upscalers (FSR 1 RCAS, NIS) only
    if ((mode == extras::UpscaleMode::Fsr1 || mode == extras::UpscaleMode::Nis) && settings.upscale.sharpness > 0.0) flags |= kGraphicsFlagSharpenActive;
    if (framegen_on) flags |= kGraphicsFlagFramegenActive;
    if (hdr.scene_hdr) flags |= kGraphicsFlagHdrScene;
    if (hdr.output != extras::OutputKind::Sdr8) flags |= kGraphicsFlagHdrOutput;
    if (effect) flags |= kGraphicsFlagEffectActive;
    info.flags = flags;

    *out = info;
    return 1;
}

int graphics_stats(GraphicsStats* out) {
    if (!out || out->version != kVersion || out->size < kGraphicsStatsSize) return 0;

    GraphicsStats stats{};
    stats.size = kGraphicsStatsSize;
    stats.version = kVersion;
    uint64_t frames = 0;
    if (nxrt::hitch_frame_age(&frames, nullptr)) stats.frames = frames;

    constexpr size_t kWindow = 240;
    float times[kWindow];
    const size_t raw = nxrt::frame_times_recent(times, kWindow);
    std::vector<float> valid;
    valid.reserve(raw);
    for (size_t i = 0; i < raw; ++i)
        if (std::isfinite(times[i]) && times[i] > 0.0f) valid.push_back(times[i]);

    if (valid.size() >= 2) {
        double sum = 0.0;
        float worst = 0.0f;
        for (float ms : valid) {
            sum += ms;
            worst = std::max(worst, ms);
        }
        std::sort(valid.begin(), valid.end());
        const size_t slow_count = std::max<size_t>(1, valid.size() / 100);
        double slow_sum = 0.0;
        for (size_t i = valid.size() - slow_count; i < valid.size(); ++i) slow_sum += valid[i];
        const double avg = sum / static_cast<double>(valid.size());
        const double slow_avg = slow_sum / static_cast<double>(slow_count);
        stats.valid = 1;
        stats.avg_ms = avg;
        stats.max_ms = worst;
        stats.fps = avg > 0.0 ? 1000.0 / avg : 0.0;
        stats.low1_fps = slow_avg > 0.0 ? 1000.0 / slow_avg : 0.0;
    }
    stats.gpu_ms = 0.0;   // NXP_GRAPHICS_CAP_GPU_METRICS is not advertised
    *out = stats;
    return 1;
}

void graphics_bind(GraphicsFrameSink sink) {
    std::lock_guard<std::mutex> lk(g_bind_mu);
    g_frame_sink = std::move(sink);
    g_renderer_bound = static_cast<bool>(g_frame_sink);
}

const GraphicsTable* graphics_table() {
    static const bool ready = [] {
        g_table.size = kGraphicsSize;
        g_table.version = kVersion;
        g_table.capabilities = &graphics_capabilities;
        g_table.info = &graphics_info;
        g_table.stats = &graphics_stats;
        return true;
    }();
    (void)ready;
    return &g_table;
}

void graphics_reset_for_tests() {
    std::lock_guard<std::mutex> lk(g_bind_mu);
    g_frame_sink = nullptr;
    g_renderer_bound = false;
}

}  // namespace nxrt::nxmod::nxp
