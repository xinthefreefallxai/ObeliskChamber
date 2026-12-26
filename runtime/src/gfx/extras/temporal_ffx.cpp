// SPDX-License-Identifier: GPL-3.0-or-later
// AMD FSR 3.1 through the FidelityFX API (temporal.h). The Vulkan DLLs are loaded at run time (ffx_files.h: the FSR SDK v2.4.0
// amd_fidelityfx_upscaler_vk.dll, through amd_fidelityfx_loader_vk.dll when it sits beside it, or the v1.1.4 amd_fidelityfx_vk.dll; MIT,
// signed by AMD). The upscaler version is the newest the DLL offers for this GPU (FSR 3.1.x; FSR 4 where AMD supports it).
//
// Linux: the same code drives the fsr4-vk library (amd_fidelityfx_upscaler_vk.so, https://github.com/Astyyyyy/fsr4-vk, GPL-3.0: supplied by the user
// and only dlopen'ed, never part of this repository), which runs AMD's FSR 4.1.1 on Vulkan (INT8 on RDNA 2 / 3, FP8 on RDNA 4) behind the ffx-api of
// SDK v1.1.4. What it asks for, and what changes here for it:
//   * VK_EXT_descriptor_buffer enabled when the device is made (ffx_device_setup, called from vk_device.cpp; only when FSR was the upscaler at the
//     start, so switching to it in a menu applies at the next start: load() says so), plus cooperative matrices and float8 for the FP8 model;
//   * colour, depth and motion vectors in SHADER_READ_ONLY_OPTIMAL (resource state COMPUTE_READ): the temporal pass keeps them in GENERAL, so they are
//     moved to the read layout around the dispatch and back (Windows: AMD's DLLs take them as storage images in GENERAL, unchanged);
//   * colour RGBA16F, depth R32F, motion RG16F, output RGBA16F: what the temporal pass already makes (no conversion), and automatic exposure (the
//     create flag the Windows path sets), so no exposure texture is needed;
//   * only the old backend descriptor (type 3), which is made first here instead of being the retry.
// Without the library, without the extension or when ffxCreateContext fails, the built-in TAAU runs and the log says why (once).
#ifdef _WIN32
#include <windows.h>
#else
#include <cwchar>
#endif

#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "extras/ffx_files.h"
#include "extras/temporal.h"
#include "nxrt/config.h"
#include "nxrt/extras.h"
#include "nxrt/gfx.h"
#include "nxrt/log.h"
#ifndef _WIN32
#include "nxrt/os/dynlib.h"
#endif

#include "../../../third_party/amd_ffx_api/api/include/ffx_api.h"
#include "../../../third_party/amd_ffx_api/api/include/ffx_api_types.h"
#include "../../../third_party/amd_ffx_api/api/include/vk/ffx_api_vk.h"
#include "../../../third_party/amd_ffx_api/upscalers/include/ffx_upscale.h"

namespace nxrt::extras {
namespace {

constexpr const char* kTag = "fsr3";
bool g_device_ready = false;   // Linux: ffx_device_setup enabled VK_EXT_descriptor_buffer for the library

#ifdef _WIN32
using Module = HMODULE;
Module module_open(const FfxPath& p) { return LoadLibraryW(p.c_str()); }
void* module_symbol(Module m, const char* name) { return reinterpret_cast<void*>(GetProcAddress(m, name)); }
std::string module_error() { return "error " + std::to_string(GetLastError()); }
constexpr const char* kOpenVerb = "LoadLibrary";
constexpr bool kInputsReadOnly = false;   // AMD's DLLs take the inputs as storage images (resource state UNORDERED_ACCESS, layout GENERAL)
#else
using Module = os::DynLib*;
Module module_open(const FfxPath& p) { return os::dynlib_open_module(p); }
void* module_symbol(Module m, const char* name) { return os::dynlib_symbol(m, name); }
std::string module_error() { return os::dynlib_error(); }
constexpr const char* kOpenVerb = "dlopen";
constexpr bool kInputsReadOnly = true;    // fsr4-vk reads colour, depth and motion as sampled images (COMPUTE_READ, SHADER_READ_ONLY_OPTIMAL)
#endif

// The ffx-api wchar_t message as UTF-8 (Windows: UTF-16 through the OS; Linux: UTF-32, converted here)
std::string narrow_message(const wchar_t* msg) {
    if (!msg) return {};
#ifdef _WIN32
    char buf[512];
    WideCharToMultiByte(CP_UTF8, 0, msg, -1, buf, sizeof buf, nullptr, nullptr);
    return buf;
#else
    std::string out;
    for (const wchar_t* c = msg; *c && out.size() < 500; ++c) {
        const uint32_t u = static_cast<uint32_t>(*c);
        if (u < 0x80) out += static_cast<char>(u);
        else if (u < 0x800) { out += static_cast<char>(0xC0 | (u >> 6)); out += static_cast<char>(0x80 | (u & 0x3F)); }
        else if (u < 0x10000) { out += static_cast<char>(0xE0 | (u >> 12)); out += static_cast<char>(0x80 | ((u >> 6) & 0x3F)); out += static_cast<char>(0x80 | (u & 0x3F)); }
        else { out += static_cast<char>(0xF0 | (u >> 18)); out += static_cast<char>(0x80 | ((u >> 12) & 0x3F)); out += static_cast<char>(0x80 | ((u >> 6) & 0x3F)); out += static_cast<char>(0x80 | (u & 0x3F)); }
    }
    return out;
#endif
}
// Bumped by temporal_ffx_version_changed (Recomp Options, FSR Version): the context is made again, with the new [upscale] fsr_version.
std::atomic<uint32_t> g_version_gen{0};
std::atomic<bool> g_fsr4_gpu{false};   // set when the DLL is loaded: an RDNA 4 GPU (temporal_ffx_fsr4_gpu, for the FSR Version row)

bool is_rdna4(const VkPhysicalDeviceProperties& pp) { return pp.vendorID == 0x1002 && (pp.deviceID & 0xFF00) == 0x7500; }   // Navi 44 / 48 (RX 9060 / 9070)

void on_message(uint32_t type, const wchar_t* msg) {
    const std::string buf = narrow_message(msg);
    if (type == FFX_API_MESSAGE_TYPE_ERROR) NXLOG_E(kTag, "%s", buf.c_str());
    else NXLOG_W(kTag, "%s", buf.c_str());
}

FfxApiResource resource(const TemporalImage& t, uint32_t state, uint32_t usage) {
    FfxApiResource r = {};
    r.resource = reinterpret_cast<void*>(t.image);
    r.state = state;
    r.description.type = FFX_API_RESOURCE_TYPE_TEXTURE2D;
    r.description.format = t.format == VK_FORMAT_R16G16B16A16_SFLOAT ? FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT
                         : t.format == VK_FORMAT_R16G16_SFLOAT     ? FFX_API_SURFACE_FORMAT_R16G16_FLOAT
                         : t.format == VK_FORMAT_R32_SFLOAT        ? FFX_API_SURFACE_FORMAT_R32_FLOAT
                                                                   : FFX_API_SURFACE_FORMAT_UNKNOWN;
    r.description.width = t.width;
    r.description.height = t.height;
    r.description.depth = 1;
    r.description.mipCount = 1;
    r.description.flags = FFX_API_RESOURCE_FLAGS_NONE;
    r.description.usage = usage;
    return r;
}

class Ffx final : public TemporalBackend {
public:
    const char* name() const override { return version_.empty() ? (kInputsReadOnly ? "FSR 4" : "FSR 3") : version_.c_str(); }
    const char* last_failure() const override { return failure_.c_str(); }

    bool load(gfx::Device& dev) {
        dev_ = &dev;
        g_fsr4_gpu.store(is_rdna4(dev.properties()), std::memory_order_relaxed);
        const FfxFind found = ffx_find_upscaler();
        const FfxPath& path = found.dll;
        if (path.empty()) {
#ifdef _WIN32
            NXLOG_W(kTag, "FSR 3 upscaling is not available: %s. Put AMD's DLLs in upscalers\\fsr next to the launcher (the release package has "
                          "them there) or name their folder in [upscale] fsr_dll; the built-in upscaler is used", found.missing.c_str());
#else
            NXLOG_W(kTag, "FSR 4 is not available: %s. Put the fsr4-vk library in upscalers/fsr next to the game or name its folder in "
                          "[upscale] fsr_dll; the built-in upscaler is used", found.missing.c_str());
#endif
            return false;
        }
        if (kInputsReadOnly && !g_device_ready) {   // Linux: the device must have been made with the library's extensions (ffx_device_setup)
            NXLOG_W(kTag, "FSR 4 needs VK_EXT_descriptor_buffer, which the Vulkan device was not made with: FSR was not the upscaler when the game "
                          "started, or this GPU lacks the extension. Restart the game with [dlss] upscaler = fsr4 to use it; the built-in upscaler is used");
            return false;
        }
        mod_ = module_open(path);
        if (!mod_) {
            NXLOG_E(kTag, "%s of %s failed (%s): the built-in upscaler is used", kOpenVerb, ffx_narrow(path).c_str(), module_error().c_str());
            return false;
        }
        create_ = reinterpret_cast<PfnFfxCreateContext>(module_symbol(mod_, "ffxCreateContext"));
        destroy_ = reinterpret_cast<PfnFfxDestroyContext>(module_symbol(mod_, "ffxDestroyContext"));
        query_ = reinterpret_cast<PfnFfxQuery>(module_symbol(mod_, "ffxQuery"));
        dispatch_ = reinterpret_cast<PfnFfxDispatch>(module_symbol(mod_, "ffxDispatch"));
        if (!create_ || !destroy_ || !query_ || !dispatch_) {
            NXLOG_E(kTag, "the %s does not export the FidelityFX API: the built-in upscaler is used", kInputsReadOnly ? "library" : "DLL");
            return false;
        }
        NXLOG_I(kTag, "FidelityFX API loaded from %s (FidelityFX SDK %s files)", ffx_narrow(path).c_str(), found.version.c_str());
        return true;
    }

    bool evaluate(VkCommandBuffer cb, const TemporalFrame& f) override {
        const uint32_t gen = g_version_gen.load(std::memory_order_acquire);   // pairs with the bump: the new fsr_version is seen
        if (gen != made_gen_) {   // a new fsr_version: made again below, and a context that failed gets another try
            made_gen_ = gen;
            failed_ = false;
            remake_ = true;
        }
        if (failed_) return false;
        if (remake_ || !ctx_ || f.render.width > max_render_.width || f.render.height > max_render_.height || f.out.width != max_out_.width || f.out.height != max_out_.height) {
            remake_ = false;
            if (!make(f.render, f.out)) {
                failed_ = true;
                return false;
            }
        }
        ffxDispatchDescUpscale d = {};
        d.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
        d.commandList = reinterpret_cast<void*>(cb);
        const uint32_t in_state = kInputsReadOnly ? FFX_API_RESOURCE_STATE_COMPUTE_READ : FFX_API_RESOURCE_STATE_UNORDERED_ACCESS;
        const uint32_t in_usage = kInputsReadOnly ? FFX_API_RESOURCE_USAGE_READ_ONLY : FFX_API_RESOURCE_USAGE_UAV;
        d.color = resource(f.color, in_state, in_usage);
        d.depth = resource(f.depth, in_state, in_usage);
        d.motionVectors = resource(f.motion, in_state, in_usage);
        d.output = resource(f.output, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS, FFX_API_RESOURCE_USAGE_UAV);
        d.jitterOffset = {f.jitter_px[0], f.jitter_px[1]};
        d.motionVectorScale = {f.mv_scale[0], f.mv_scale[1]};
        d.renderSize = {f.render.width, f.render.height};
        d.upscaleSize = {f.out.width, f.out.height};
        d.enableSharpening = f.sharpness > 0.0f;
        d.sharpness = f.sharpness;
        d.frameTimeDelta = f.frame_ms;
        d.preExposure = 1.0f;
        d.reset = f.reset;
        d.cameraNear = f.near_z;   // FSR orders near / far itself from the inverted-depth flag
        d.cameraFar = f.far_z;
        d.cameraFovAngleVertical = f.fov_y;
        d.viewSpaceToMetersFactor = 1.0f;
        if (kInputsReadOnly) inputs_layout(cb, f, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        const ffxReturnCode_t r = dispatch_(&ctx_, &d.header);
        if (kInputsReadOnly) inputs_layout(cb, f, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
        if (r != FFX_API_RETURN_OK) {
            NXLOG_E(kTag, "ffxDispatch failed (%u): %s off", r, name());
            failure_ = std::string("ffxDispatch failed (") + std::to_string(r) + ")";
            failed_ = true;
            return false;
        }
        return true;
    }

private:
    // Linux: colour, depth and motion vectors between GENERAL (the temporal pass's layout for them) and the sampled layout fsr4-vk reads them in.
    void inputs_layout(VkCommandBuffer cb, const TemporalFrame& f, VkImageLayout from, VkImageLayout to) {
        const bool entering = to == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        VkImageMemoryBarrier2 b[3];
        const VkImage imgs[3] = {f.color.image, f.depth.image, f.motion.image};
        for (int i = 0; i < 3; ++i) {
            b[i] = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            b[i].srcStageMask = entering ? VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT : VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
            b[i].srcAccessMask = entering ? (VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT) : VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
            b[i].dstStageMask = entering ? VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT : VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            b[i].dstAccessMask = entering ? VK_ACCESS_2_SHADER_SAMPLED_READ_BIT : (VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT);
            b[i].oldLayout = from;
            b[i].newLayout = to;
            b[i].srcQueueFamilyIndex = b[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b[i].image = imgs[i];
            b[i].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        }
        VkDependencyInfo dep = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dep.imageMemoryBarrierCount = 3;
        dep.pImageMemoryBarriers = b;
        vkCmdPipelineBarrier2(cb, &dep);
    }

    bool make(VkExtent2D render, VkExtent2D out) {
        if (ctx_) {
            dev_->wait_idle();
            destroy_(&ctx_, nullptr);
            ctx_ = nullptr;
        }
        ffxCreateBackendVKDesc be = {};
        be.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
        be.deviceContext.vkDevice = dev_->device();
        be.deviceContext.vkPhysicalDevice = dev_->physical();
        be.deviceContext.vkDeviceProcAddr = vkGetDeviceProcAddr;
        // [upscale] fsr_version (auto, default): the SDK 2.x upscaler DLL carries FSR 3.1 and FSR 4 and hands out the newest one it has
        // for the GPU unless told otherwise. On an RDNA2 card that was the FSR 4 model at 0.1 fps, and FSR 4.1.2 crashed AMD's driver in
        // vkCmdPipelineBarrier (4 crashes in 21 min against none in 236 min of 3.1.6), both measured by the Xenoblade 2 recomp
        // (weile10000/xc2-ns2-recomp). auto asks for 3.1 except on RDNA 4 (RX 9000), the GPUs FSR 4 is made for; "3.1", "4" or any
        // other prefix of a version name asks for that one. The v1.1.4 DLL offers only 3.1, so nothing changes with it.
        ffxOverrideVersion ov = {};
        bool override_ready = false;
        {
            std::string want = nxrt::config_get_str("upscale", "fsr_version", "auto");
            const VkPhysicalDeviceProperties& pp = dev_->properties();
            const bool rdna4 = is_rdna4(pp);
            std::string lw = want;   // "Auto" written by hand is auto too (version names stay as written: the DLL's names are matched as they are)
            for (char& ch : lw) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            // auto on RDNA 4 also needs every feature FSR 4's shaders declare enabled on the device (DeviceFeatures::fsr4_shader_features):
            // under Proton (GE-Proton11-14) winevulkan passes VK_NV_cooperative_matrix2 through without cooperativeMatrixConversions, so its
            // shaders would run with a feature the device was created without (VUID-VkShaderModuleCreateInfo-pCode-08740, PR 384's runs).
            // Then auto asks for 3.1; fsr_version = 4 still asks for FSR 4.
            if (kInputsReadOnly) {
                if (want.empty() || lw == "auto") want.clear();   // fsr4-vk (Linux) offers FSR 4 only: its default
            } else if (want.empty() || lw == "auto") {
                const bool fsr4_ok = rdna4 && dev_->features().fsr4_shader_features;
                if (rdna4 && !fsr4_ok) {
                    static bool said = false;
                    if (!said) {
                        said = true;
                        NXLOG_W(kTag, "RDNA 4, but the device lacks a feature FSR 4's shaders need (see the 'FSR 4 shader features' line): "
                                      "[upscale] fsr_version = auto asks for 3.1; set it to 4 to ask for FSR 4 anyway");
                    }
                }
                want = fsr4_ok ? "" : "3.1";
            }
            if (!want.empty()) {
                ffxQueryDescGetVersions qv = {};
                qv.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
                qv.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
                qv.device = &be.deviceContext;
                uint64_t count = 8, ids[8] = {};
                const char* names[8] = {};
                qv.outputCount = &count;
                qv.versionIds = ids;
                qv.versionNames = names;
                if (query_(nullptr, &qv.header) == FFX_API_RETURN_OK && count > 0) {
                    std::string list;
                    for (uint64_t i = 0; i < count && i < 8; ++i) list += std::string(list.empty() ? "" : ", ") + (names[i] ? names[i] : "?");
                    for (uint64_t i = 0; i < count && i < 8 && !override_ready; ++i) {
                        if (names[i] && std::string(names[i]).rfind(want, 0) == 0) {
                            ov.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
                            ov.versionId = ids[i];
                            ov.header.pNext = &be.header;
                            override_ready = true;
                        }
                    }
                    static std::string told;
                    if (told != list + want) {
                        told = list + want;
                        if (override_ready) NXLOG_I(kTag, "the DLL offers %s; using %s ([upscale] fsr_version)", list.c_str(), want.c_str());
                        else NXLOG_W(kTag, "the DLL offers %s, none named %s ([upscale] fsr_version): its default is used", list.c_str(), want.c_str());
                    }
                }   // the v1.1.4 DLL answers no version query: it has only FSR 3.1
            }
        }
        ffxCreateContextDescUpscale cd = {};
        cd.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
        cd.header.pNext = override_ready ? &ov.header : &be.header;
        cd.flags = FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE | FFX_UPSCALE_ENABLE_DEPTH_INVERTED | FFX_UPSCALE_ENABLE_AUTO_EXPOSURE;
        cd.maxRenderSize = {render.width, render.height};
        cd.maxUpscaleSize = {out.width, out.height};
        cd.fpMessage = &on_message;
        ffxCreateBackendVKDesc_DEPRECATED old = {};
        old.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK_DEPRECATED;
        old.vkDevice = dev_->device();
        old.vkPhysicalDevice = dev_->physical();
        old.vkDeviceProcAddr = vkGetDeviceProcAddr;
        if (kInputsReadOnly) {   // fsr4-vk (ffx-api of SDK v1.1.4) knows only the older backend descriptor: no failed first attempt and its error message
            if (override_ready) ov.header.pNext = &old.header;
            cd.header.pNext = override_ready ? &ov.header : &old.header;
        }
        ffxReturnCode_t r = create_(&ctx_, &cd.header, nullptr);
        if (r != FFX_API_RETURN_OK && !kInputsReadOnly) {   // the v1.1.4 DLL knows only the older backend descriptor
            if (override_ready) ov.header.pNext = &old.header;
            cd.header.pNext = override_ready ? &ov.header : &old.header;
            ctx_ = nullptr;
            r = create_(&ctx_, &cd.header, nullptr);
        }
        if (r != FFX_API_RETURN_OK) {
            NXLOG_E(kTag, "ffxCreateContext (upscale %ux%u -> %ux%u) failed (%u): %s off", render.width, render.height, out.width, out.height, r,
                    kInputsReadOnly ? "FSR 4" : "FSR 3");
            failure_ = std::string("ffxCreateContext failed (") + std::to_string(r) + ")";
            ctx_ = nullptr;
            return false;
        }
        max_render_ = render;
        max_out_ = out;
        ffxQueryGetProviderVersion pv = {};
        pv.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
        if (query_(&ctx_, &pv.header) == FFX_API_RETURN_OK && pv.versionName) version_ = std::string("FSR ") + pv.versionName;
        NXLOG_I(kTag, "context made: %s, %ux%u -> %ux%u, HDR, inverted depth, auto exposure", name(), render.width, render.height, out.width, out.height);
        if (kInputsReadOnly) NXLOG_I(kTag, "FSR 4 runs in place of the built-in upscaler (fsr4-vk library; FSR4_VK_WATERMARK=1 draws its banner on the picture)");
        return true;
    }

    gfx::Device* dev_ = nullptr;
    Module mod_ = nullptr;
    PfnFfxCreateContext create_ = nullptr;
    PfnFfxDestroyContext destroy_ = nullptr;
    PfnFfxQuery query_ = nullptr;
    PfnFfxDispatch dispatch_ = nullptr;
    ffxContext ctx_ = nullptr;
    VkExtent2D max_render_ = {}, max_out_ = {};
    std::string version_, failure_;
    bool failed_ = false;
    bool remake_ = false;
    uint32_t made_gen_ = 0;
};

}  // namespace

bool temporal_ffx_available() { return !ffx_find_upscaler().dll.empty(); }

bool temporal_ffx_ready() { return temporal_ffx_available() && (!kInputsReadOnly || g_device_ready); }

void ffx_device_setup(const std::vector<VkExtensionProperties>& have, std::vector<const char*>& exts, void** chain) {
#ifdef _WIN32
    (void)have; (void)exts; (void)chain;
#else
    // Only when FSR is what the game starts with: a different upscaler leaves the device exactly as it was.
    std::string word = nxrt::config_get_str("dlss", "upscaler", "taau");
    for (char& c : word) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    std::string mode = nxrt::config_get_str("upscale", "mode", "off");
    for (char& c : mode) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (word != "fsr3" && word != "fsr" && !(kFsr4Word && word == "fsr4") && mode != "fsr3") return;
    if (!temporal_ffx_available()) return;   // load() names the missing file when the upscaler is asked for
    auto has = [&have](const char* n) {
        for (const VkExtensionProperties& e : have)
            if (!std::strcmp(e.extensionName, n)) return true;
        return false;
    };
    auto listed = [&exts](const char* n) {
        for (const char* e : exts)
            if (!std::strcmp(e, n)) return true;
        return false;
    };
    if (!has(VK_EXT_DESCRIPTOR_BUFFER_EXTENSION_NAME)) {
        NXLOG_W(kTag, "this GPU's driver lacks VK_EXT_descriptor_buffer, which the fsr4-vk library needs: FSR 4 off, the built-in upscaler is used");
        return;
    }
    // filled by the availability query of vk_device.cpp and enabled with the rest of its chain (static: the chain outlives this call)
    static VkPhysicalDeviceDescriptorBufferFeaturesEXT db = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_BUFFER_FEATURES_EXT};
    static VkPhysicalDeviceCooperativeMatrixFeaturesKHR cm = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR};
    static VkPhysicalDeviceShaderFloat8FeaturesEXT f8 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_FLOAT8_FEATURES_EXT};
    std::string names = VK_EXT_DESCRIPTOR_BUFFER_EXTENSION_NAME;
    if (!listed(VK_EXT_DESCRIPTOR_BUFFER_EXTENSION_NAME)) exts.push_back(VK_EXT_DESCRIPTOR_BUFFER_EXTENSION_NAME);
    db.pNext = *chain;
    *chain = &db;
    if (has(VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME)) {   // the FP8 model (RDNA 4) multiplies with cooperative matrices; the INT8 one does not
        if (!listed(VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME)) exts.push_back(VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME);
        cm.pNext = *chain;
        *chain = &cm;
        names += ", " VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME;
        if (has(VK_EXT_SHADER_FLOAT8_EXTENSION_NAME)) {
            if (!listed(VK_EXT_SHADER_FLOAT8_EXTENSION_NAME)) exts.push_back(VK_EXT_SHADER_FLOAT8_EXTENSION_NAME);
            f8.pNext = *chain;
            *chain = &f8;
            names += ", " VK_EXT_SHADER_FLOAT8_EXTENSION_NAME;
        }
    }
    g_device_ready = true;
    NXLOG_I(kTag, "the device is made with what the fsr4-vk library needs (extensions: %s)", names.c_str());
#endif
}
void temporal_ffx_version_changed() { g_version_gen.fetch_add(1, std::memory_order_release); }

bool temporal_ffx_fsr4_gpu() { return g_fsr4_gpu.load(std::memory_order_relaxed); }

TemporalBackend* temporal_ffx(void* gfx_device) {
    static Ffx* inst = nullptr;
    static bool tried = false;
    if (!tried && gfx_device) {
        tried = true;
        auto* f = new Ffx();
        if (f->load(*static_cast<gfx::Device*>(gfx_device))) inst = f;
        else delete f;
    }
    return inst;
}

}  // namespace nxrt::extras
