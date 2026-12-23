// SPDX-License-Identifier: GPL-3.0-or-later
// [dlss] dlss5 (experimental, off by default): NVIDIA's DLSS 5, a neural rendering model that adds detail and light to the picture, run on
// what DLSS has just made and before the game's post effects, tone map and HUD, so menus and text never pass through it. The player supplies
// NVIDIA's nvngx_dlssnr.dll (extras/ngx_dlss_nr.h); it runs on RTX 50 cards.
// Ported from Longshot's DLSS 5 (MagicBeanDev, GPL-3.0-or-later; gpu/vk/vk_dlss.cpp neural_render and dlss_nr_chain), without its path for
// modified NVIDIA files. Four steps a frame: METER (an exposure for the picture), PREPARE (the model's inputs at its working size), NVIDIA's
// evaluation, COMPOSITE (the model's change put onto the picture). Whatever fails, DLSS's picture stays as it was.
#pragma once
#include "nvn_gpu_internal.h"

namespace nxrt::nvn::be {

struct DlssNrFrame {
    uint32_t net = 0;                      // the DLSS network the picture is of
    const gfx::Image* picture = nullptr;   // DLSS's result, rgba16f, changed in place
    const gfx::Image* depth = nullptr;     // r32f
    const gfx::Image* motion = nullptr;    // rg16f, previous minus current position as a fraction of the picture
    bool depth_inverted = false, reset = false;
    float frame_ms = 16.7f;
};

// Render thread. wanted: it is on and can run, as far as is known, so the caller keeps DLSS's result in an image of ours. When it is off, or
// cannot run, this only reads a flag or two and the frame is recorded as if this file were not here.
bool dlss_nr_wanted();
// After DLSS's evaluation: every image in GENERAL layout, no pass open. True when the picture was changed (its writes are made visible).
bool dlss_nr_run(gpu::Frame& f, const DlssNrFrame& in);
void dlss_nr_idle();       // an evaluation it has no part in: what it made is let go after two seconds off
void dlss_nr_upscaler_failed();   // DLSS itself failed: with the model made, it stops (else the two could take turns running out of video memory)
void dlss_nr_shutdown();   // the device idle

}  // namespace nxrt::nvn::be
