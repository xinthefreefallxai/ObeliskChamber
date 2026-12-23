// SPDX-License-Identifier: GPL-3.0-or-later
// NVIDIA's DLSS 5 (neural rendering, "DLSSNR") through NGX, the part of NVIDIA's driver that runs DLSS. NVIDIA has not published a Streamline
// plugin for it yet, so this calls the NGX core the driver installed (_nvngx.dll), which Streamline has already loaded and started for DLSS,
// with the folder of its own DLLs as NGX's first search folder: nvngx_dlssnr.dll is looked for there. Only NGX's ordinary functions are
// used, as for any NGX feature, and NVIDIA's file is used as NVIDIA signed it. Nothing of NVIDIA's is part of this project: the declarations
// here are our own, of what the public NGX SDK documents (github.com/NVIDIA/DLSS).
// The feature's number (18), its parameter names and their use are from Longshot's gpu/vk/vk_dlss.cpp (MagicBeanDev, GPL-3.0-or-later), which
// credits HypeZ85's Hookshot pull request 1590 and the OptiScaler DLSS-NR fork (Dagherbou, GPL-3.0). That the core's exports are the SDK's
// functions is from OptiScaler (NVNGX_Proxy.h).
#pragma once
#include <volk.h>

#include <cstdint>
#include <string>

namespace nxrt::extras {

struct NgxNrImage {
    VkImage image = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    uint32_t width = 0, height = 0;
};
// What a feature is made with (dlss_nr_settings.h Model).
struct NgxNrCreate {
    uint32_t width = 0, height = 0;
    float intensity = 1, structure = 1, tone = 1, skin = 1;
    int style = 0, preset = 0;
    bool skin_mask = true;
};
// One evaluation: every image is of the feature's size, in VK_IMAGE_LAYOUT_GENERAL.
struct NgxNrEval {
    NgxNrImage color;    // the square root of linear light, 0..1
    NgxNrImage depth;    // r32f, 0 near
    NgxNrImage motion;   // rg16f, previous minus current position in pixels
    NgxNrImage output;   // rgba16f, storage
    bool reset = false;
};
struct NgxNrFeature {
    void* handle = nullptr;
    void* params = nullptr;
};

enum class NgxNrCore { Ready, NotLoaded, NoExports, OtherLayout };
// The driver's NGX core, found and checked once it is loaded (NotLoaded: ask again later). Render thread.
NgxNrCore ngx_nr_core();
// NGX's answer about DLSS 5 on this GPU; false: it could not be asked.
struct NgxNrCaps {
    bool queried = false, available = false, needs_driver = false;
    uint32_t init_result = 0;
};
bool ngx_nr_caps(NgxNrCaps* out);
// Records the feature's creation into cb. The result code is NGX's; on a failure `out` may hold parameters to release.
uint32_t ngx_nr_create(VkCommandBuffer cb, const NgxNrCreate& c, NgxNrFeature* out);
uint32_t ngx_nr_evaluate(VkCommandBuffer cb, const NgxNrFeature& f, const NgxNrEval& e);
void ngx_nr_release(NgxNrFeature& f);   // the GPU done with it

// nvngx_dlssnr.dll in the DLSS folder (temporal_dlss.cpp).
bool dlss_nr_file(std::wstring* path = nullptr);
bool dlss_nr_file_signed(const std::wstring& path);   // it carries NVIDIA's signature, unchanged; reads the whole file, so not on a thread that must not wait

}  // namespace nxrt::extras
