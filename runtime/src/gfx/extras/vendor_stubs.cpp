// SPDX-License-Identifier: GPL-3.0-or-later
// The vendor upscalers and frame generation, compiled out (cmake option NXRT_VENDOR_UPSCALERS=OFF, the Linux default): AMD FSR 3 / FSR 4
// (temporal_ffx.cpp, framegen_ffx.cpp, ffx_files.cpp), Intel XeSS (temporal_xess.cpp) and NVIDIA DLSS / DLAA / DLSS-G through Streamline
// (temporal_dlss.cpp) are Windows DLLs the runtime loads at run time. This file is built instead of those five and defines the same entry
// points (temporal.h, framegen_ffx.h, ffx_files.h, framegen.h) as "not available": no backend, no files, no extra queues, no Streamline.
// A temporal mode the player still asks for (an ini, an old controls.ini) falls back to the built-in TAAU where the callers read the
// setting (extras_state.cpp effective_mode, framegen.cpp fg_setting, render_status.cpp, upscaler_word_for_build) with one log line there;
// the F1 menu does not list the vendor upscalers (play_ui.cpp). FSR 1, NIS and TAAU are unaffected.
// With NXRT_FFX_UPSCALER (Linux default) temporal_ffx.cpp and ffx_files.cpp are built too (the fsr4-vk library through ffx-api) and this file leaves
// out the entry points they define.
#include <string>

#include "extras/ffx_files.h"
#include "extras/framegen.h"
#include "extras/framegen_ffx.h"
#include "extras/temporal.h"

namespace nxrt::extras {

// ---- temporal.h ------------------------------------------------------------------------------------------------------------------
#if !NXRT_FFX_UPSCALER
TemporalBackend* temporal_ffx(void*) { return nullptr; }
bool temporal_ffx_available() { return false; }
bool temporal_ffx_ready() { return false; }
void ffx_device_setup(const std::vector<VkExtensionProperties>&, std::vector<const char*>&, void**) {}
#endif
TemporalBackend* temporal_dlss(void*, bool) { return nullptr; }
TemporalBackend* temporal_xess(void*) { return nullptr; }
bool temporal_dlss_available() { return false; }
bool temporal_xess_available() { return false; }
bool temporal_xess_ready() { return false; }
void xess_instance_setup(const std::vector<VkExtensionProperties>&, std::vector<const char*>&) {}
void xess_device_setup(VkInstance, VkPhysicalDevice, const std::vector<VkExtensionProperties>&, std::vector<const char*>&, void**) {}
void xess_shutdown() {}
bool streamline_framegen_files() { return false; }
bool temporal_dlss_started() { return false; }
PFN_vkGetInstanceProcAddr streamline_preinit() { return nullptr; }   // the normal loader
bool streamline_framegen_available() { return false; }
void streamline_check_framegen(VkPhysicalDevice) {}
void streamline_shutdown() {}
void* streamline_proc(const char*) { return nullptr; }               // framegen.h: Streamline was not started

// ---- framegen_ffx.h --------------------------------------------------------------------------------------------------------------
bool ffx_fg_wanted() { return false; }
bool ffx_fg_files() { return false; }
uint32_t ffx_fg_extra_queues(uint32_t) { return 0; }
void ffx_fg_install(gfx::Device&, uint32_t) {}
bool ffx_fg_frame(VkCommandBuffer, const FfxFgFrame&) { return false; }
uint64_t ffx_fg_present_count() { return 0; }
bool ffx_fg_owns_swapchain() { return false; }

// ---- ffx_files.h -----------------------------------------------------------------------------------------------------------------
#if !NXRT_FFX_UPSCALER
FfxFind ffx_find_upscaler() {
    FfxFind f;
    f.missing = "built without the vendor upscalers (NXRT_VENDOR_UPSCALERS=OFF)";
    return f;
}
FfxFind ffx_find_framegen() { return ffx_find_upscaler(); }
std::string ffx_narrow(const FfxPath& w) {
    std::string out;
    for (const auto c : w) out += c < 128 ? static_cast<char>(c) : '?';
    return out;
}
#endif

}  // namespace nxrt::extras
