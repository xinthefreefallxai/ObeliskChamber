// SPDX-License-Identifier: GPL-3.0-or-later
// DLSS 5 through the driver's NGX core (ngx_dlss_nr.h).
#include "extras/ngx_dlss_nr.h"

#include <windows.h>

#include <cstddef>
#include <cstdio>
#include <type_traits>

#include "nxrt/log.h"

namespace nxrt::extras {
namespace {

constexpr const char* kTag = "dlss5";
constexpr int kFeatureNr = 18;   // DLSS 5's NGX feature number
constexpr uint32_t kFail = 0xBAD00000u;

using Result = uint32_t;
struct Core {
    Result (*caps)(void** params) = nullptr;
    Result (*destroy)(void* params) = nullptr;
    Result (*create)(VkCommandBuffer cb, int feature, void* params, void** handle) = nullptr;
    Result (*evaluate)(VkCommandBuffer cb, const void* handle, const void* params, void* callback) = nullptr;
    Result (*release)(void* handle) = nullptr;
};
Core g_core;
NgxNrCore g_state = NgxNrCore::NotLoaded;

// NGX's parameter object is a C++ interface of overloaded virtual functions (nvsdk_ngx_params.h). The Microsoft C++ ABI, which NVIDIA's DLL has,
// lays a run of overloads out last to first, so the slots are named here instead of leaving them to the compiler building this file.
enum Slot { kSetPointer = 0, kSetInt = 3, kSetUint = 4, kSetFloat = 6, kGetPointer = 8, kGetInt = 11, kGetUint = 12, kGetFloat = 14 };
template <class Fn>
Fn slot(const void* p, Slot s) {
    return reinterpret_cast<Fn>((*static_cast<void* const* const*>(p))[s]);
}
void set_ptr(void* p, const char* k, void* v) { slot<void (*)(void*, const char*, void*)>(p, kSetPointer)(p, k, v); }
void set_ui(void* p, const char* k, uint32_t v) { slot<void (*)(void*, const char*, uint32_t)>(p, kSetUint)(p, k, v); }
void set_f(void* p, const char* k, float v) { slot<void (*)(void*, const char*, float)>(p, kSetFloat)(p, k, v); }
Result get_ptr(const void* p, const char* k, void** v) { return slot<Result (*)(const void*, const char*, void**)>(p, kGetPointer)(p, k, v); }
Result get_i(const void* p, const char* k, int* v) { return slot<Result (*)(const void*, const char*, int*)>(p, kGetInt)(p, k, v); }
Result get_ui(const void* p, const char* k, uint32_t* v) { return slot<Result (*)(const void*, const char*, uint32_t*)>(p, kGetUint)(p, k, v); }
Result get_f(const void* p, const char* k, float* v) { return slot<Result (*)(const void*, const char*, float*)>(p, kGetFloat)(p, k, v); }
bool failed(Result r) { return (r & 0xFFF00000u) == kFail; }

// Values of our own written and read back: a driver whose object is laid out otherwise is not used.
bool layout_ok(void* p) {
    int here = 0;
    uint32_t u = 0;
    float f = 0;
    void* v = nullptr;
    set_ui(p, "ObeliskChamber.Uint", 0x5A17u);
    set_f(p, "ObeliskChamber.Float", 0.375f);
    set_ptr(p, "ObeliskChamber.Pointer", &here);
    return !failed(get_ui(p, "ObeliskChamber.Uint", &u)) && u == 0x5A17u && !failed(get_f(p, "ObeliskChamber.Float", &f)) && f == 0.375f &&
           !failed(get_ptr(p, "ObeliskChamber.Pointer", &v)) && v == &here;
}

// NVSDK_NGX_Resource_VK (nvsdk_ngx_defs_vk.h) holding an image view.
struct Resource {
    VkImageView view;
    VkImage image;
    VkImageSubresourceRange range;
    VkFormat format;
    uint32_t width, height;
    int type;   // 0: an image view
    bool read_write;
};
static_assert(sizeof(void*) == 8 && offsetof(Resource, format) == 36 && offsetof(Resource, type) == 48 && offsetof(Resource, read_write) == 52 &&
                  sizeof(Resource) == 56,
              "NVSDK_NGX_Resource_VK");
Resource resource(const NgxNrImage& i, bool write) {
    return {i.view, i.image, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}, i.format, i.width, i.height, 0, write};
}

}  // namespace

NgxNrCore ngx_nr_core() {
    if (g_state != NgxNrCore::NotLoaded) return g_state;
    const HMODULE m = GetModuleHandleW(L"_nvngx.dll");
    if (!m) return g_state;
    auto get = [&](auto& fn, const char* name) {
        fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(reinterpret_cast<void*>(GetProcAddress(m, name)));
        if (!fn) NXLOG_W(kTag, "the driver's _nvngx.dll has no %s", name);
        return fn != nullptr;
    };
    bool ok = get(g_core.caps, "NVSDK_NGX_VULKAN_GetCapabilityParameters");
    ok = get(g_core.destroy, "NVSDK_NGX_VULKAN_DestroyParameters") && ok;
    ok = get(g_core.create, "NVSDK_NGX_VULKAN_CreateFeature") && ok;
    ok = get(g_core.evaluate, "NVSDK_NGX_VULKAN_EvaluateFeature") && ok;
    ok = get(g_core.release, "NVSDK_NGX_VULKAN_ReleaseFeature") && ok;
    if (!ok) return g_state = NgxNrCore::NoExports;
    void* p = nullptr;
    const Result r = g_core.caps(&p);
    if (failed(r) || !p) {   // NGX not started on this device yet, or it failed: the caller stops asking after a while
        static bool told = false;
        if (!told) NXLOG_W(kTag, "NGX gives no parameters yet (%#x)", r);
        told = true;
        return g_state;
    }
    const bool same = layout_ok(p);
    g_core.destroy(p);
    if (!same) NXLOG_W(kTag, "NGX's parameter object is not laid out as expected in this driver: DLSS 5 is not used");
    return g_state = same ? NgxNrCore::Ready : NgxNrCore::OtherLayout;
}

bool ngx_nr_caps(NgxNrCaps* out) {
    *out = {};
    if (g_state != NgxNrCore::Ready) return false;
    void* p = nullptr;
    const Result r = g_core.caps(&p);
    if (failed(r) || !p) {
        NXLOG_W(kTag, "NGX's capabilities could not be read (%#x)", r);
        return false;
    }
    int available = 0, init = 0, driver = 0;
    const Result q = get_i(p, "DLSSNR.Available", &available);
    get_i(p, "DLSSNR.FeatureInitResult", &init);
    get_i(p, "DLSSNR.NeedsUpdatedDriver", &driver);   // not every version of the file gives it
    g_core.destroy(p);
    out->queried = !failed(q);
    out->available = available != 0;
    out->init_result = static_cast<uint32_t>(init);
    out->needs_driver = driver != 0;
    NXLOG_I(kTag, "NVIDIA's answer: available %d (query %#x), init result %#x, needs a newer driver %d", available, q, out->init_result, driver);
    return true;
}

uint32_t ngx_nr_create(VkCommandBuffer cb, const NgxNrCreate& c, NgxNrFeature* out) {
    *out = {};
    if (g_state != NgxNrCore::Ready) return kFail;
    const Result r = g_core.caps(&out->params);
    if (failed(r) || !out->params) return failed(r) ? r : kFail;
    void* p = out->params;
    set_ui(p, "CreationNodeMask", 1);
    set_ui(p, "VisibilityNodeMask", 1);
    set_ui(p, "DLSSNR.Enabled", 1);
    set_ui(p, "DLSSNR.Width", c.width);
    set_ui(p, "DLSSNR.Height", c.height);
    set_ui(p, "DLSSNR.Hint.Render.Preset", static_cast<uint32_t>(c.preset));
    set_ui(p, "DLSSNR.Style", static_cast<uint32_t>(c.style));
    set_ui(p, "DLSSNR.UseAutoMask", c.skin_mask ? 1 : 0);
    set_ui(p, "DLSSNR.UICorrection", 1);
    set_f(p, "DLSSNR.Intensity", c.intensity);
    set_f(p, "DLSSNR.LocalStructureStrength", c.structure);
    set_f(p, "DLSSNR.LocalToneStrength", c.tone);
    set_f(p, "DLSSNR.SkinStructureStrength", c.skin);
    const Result cr = g_core.create(cb, kFeatureNr, p, &out->handle);
    return !failed(cr) && !out->handle ? kFail : cr;
}

uint32_t ngx_nr_evaluate(VkCommandBuffer cb, const NgxNrFeature& f, const NgxNrEval& e) {
    if (g_state != NgxNrCore::Ready || !f.handle || !f.params) return kFail;
    void* p = f.params;
    Resource color = resource(e.color, false), depth = resource(e.depth, false), motion = resource(e.motion, false), output = resource(e.output, true);
    set_ptr(p, "DLSSNR.Color", &color);
    set_ptr(p, "DLSSNR.Depth", &depth);
    set_ptr(p, "DLSSNR.MVec", &motion);
    set_ptr(p, "DLSSNR.Output", &output);
    set_ui(p, "DLSSNR.DepthInverted", 0);
    set_ui(p, "DLSSNR.Reset", e.reset ? 1 : 0);
    for (const char* image : {"Color", "Output", "Depth", "MVec"}) {
        const struct { const char* name; uint32_t v; } part[] = {{"BaseX", 0}, {"BaseY", 0}, {"Width", e.color.width}, {"Height", e.color.height}};
        for (const auto& x : part) {
            char key[64];
            std::snprintf(key, sizeof key, "DLSSNR.%sSubrect%s", image, x.name);
            set_ui(p, key, x.v);
        }
    }
    set_f(p, "DLSSNR.MVecScaleX", 1.0f);
    set_f(p, "DLSSNR.MVecScaleY", 1.0f);
    return g_core.evaluate(cb, f.handle, p, nullptr);
}

void ngx_nr_release(NgxNrFeature& f) {
    if (f.handle && g_core.release) g_core.release(f.handle);
    if (f.params && g_core.destroy) g_core.destroy(f.params);
    f = {};
}

}  // namespace nxrt::extras
