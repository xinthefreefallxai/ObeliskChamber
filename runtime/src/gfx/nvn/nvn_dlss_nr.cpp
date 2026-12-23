// SPDX-License-Identifier: GPL-3.0-or-later
// DLSS 5 after DLSS (nvn_dlss_nr.h).
#include "nvn_dlss_nr.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "dlss_nr_settings.h"
#include "extras/ngx_dlss_nr.h"
#include "extras/temporal.h"
#include "nxrt/config.h"
#include "nxrt/log.h"
#include "nxrt/nvn_backend.h"
#include "nxrt/svc.h"

namespace nxrt::nvn::be {
namespace {

using dlss_nr::Issue;
using gpu::device;
using gpu::Frame;
constexpr const char* kTag = "dlss5";

#include "dlss_nr_shaders.inc"

struct Push {
    int32_t full[2], size[2], render[2];
    float detail, color, guard, exposure, blend;
    uint32_t flags;
};
static_assert(sizeof(Push) == 48, "push block of gen_dlss_nr_shaders.py");
constexpr uint32_t kReset = 1, kDepthInverted = 2;
constexpr uint32_t kSamplers = 6, kBindings = 9;

// ---- shared with the menu's thread ---------------------------------------------------------------------------------------------------
std::mutex g_mu;
dlss_nr::Settings g_settings;               // g_mu
std::atomic<bool> g_on{false};
std::atomic<bool> g_turned_on{false};       // from off to on: what stopped it before may be gone
std::atomic<uint32_t> g_generation{0};      // goes up when g_settings changes; 0: the ini has not been read
std::atomic<Issue> g_issue{Issue::None};
std::atomic<bool> g_running{false};         // the last evaluation went through the model
std::atomic<int> g_signed{0};               // the file's signature: 0 not looked at, 1 being checked, 2 NVIDIA's, 3 not
std::atomic<bool> g_closing{false};         // the process is ending: the model is not run again
std::atomic<uint64_t> g_last_serial{0};     // the last submission that runs the model

void load_settings() {
    dlss_nr::Settings s;
    s.on = config_get_bool("dlss", "dlss5", false);
    s.model.intensity = static_cast<float>(config_get_double("dlss", "dlss5_intensity", 1.62));
    s.model.structure = static_cast<float>(config_get_double("dlss", "dlss5_structure", 1.22));
    s.model.tone = static_cast<float>(config_get_double("dlss", "dlss5_tone", 1.14));
    s.model.skin = static_cast<float>(config_get_double("dlss", "dlss5_skin", 0.74));
    s.model.skin_mask = config_get_bool("dlss", "dlss5_skin_mask", true);
    s.model.preset = static_cast<int>(config_get_int("dlss", "dlss5_preset", 2));
    s.model.scale = static_cast<int>(config_get_int("dlss", "dlss5_scale", 65));
    std::string style = config_get_str("dlss", "dlss5_style", "cinematic");
    for (char& c : style) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    s.model.style = style == "standard" ? 0 : style == "natural" ? 1 : 2;
    s.blend.detail = static_cast<float>(config_get_double("dlss", "dlss5_detail", 1.64));
    s.blend.color = static_cast<float>(config_get_double("dlss", "dlss5_color", 1.26));
    s.blend.guard = static_cast<float>(config_get_double("dlss", "dlss5_guard", 1.7));
    s.blend.exposure = static_cast<float>(config_get_double("dlss", "dlss5_exposure", 0.0));
    s.model = s.model.clamped();
    s.blend = s.blend.clamped();
    std::lock_guard<std::mutex> lk(g_mu);
    g_settings = s;
    if (s.on && !g_on.load()) g_turned_on.store(true);
    g_on.store(s.on);
    g_generation.fetch_add(1);
}

// ---- the render thread's -------------------------------------------------------------------------------------------------------------
struct Img {
    gfx::Image img;
    bool init = false;   // in GENERAL layout
};
struct State {
    uint32_t generation = 0;
    dlss_nr::Settings set;
    bool asked = false;           // NGX has said that it can run
    int core_tries = 0;
    // pipelines, made once and kept to the shutdown
    VkSampler sampler = VK_NULL_HANDLE;
    VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline meter = VK_NULL_HANDLE, prepare = VK_NULL_HANDLE, composite = VK_NULL_HANDLE;
    // the model and its images
    extras::NgxNrFeature feature;
    VkExtent2D size = {}, full = {};
    dlss_nr::Edits edits;
    uint64_t evals = 0, made_at = 0;
    std::shared_ptr<bool> retiring;   // set when the GPU is done with the last feature and it has been released
    Img exposure, color, depth, motion, output;
    bool history = false;         // the last evaluation of `net` went through the model
    uint32_t net = 0;
    int64_t net_ms = 0, off_ms = 0;
};
State& st() {
    static State& s = *new State();   // never destroyed: dlss_nr_shutdown empties it while there is a device
    return s;
}

int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

void drop_image(Img& i) {
    if (i.img) {
        gfx::Image old = i.img;
        gpu::defer_destroy_vk([old]() mutable { device().destroy_image(old); });
    }
    i = Img();
}
bool ensure(Img& i, VkExtent2D e, VkFormat fmt, const char* name) {
    if (i.img && i.img.extent.width == e.width && i.img.extent.height == e.height) return true;
    drop_image(i);
    gfx::ImageDesc d;
    d.format = fmt;
    d.width = e.width;
    d.height = e.height;
    d.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    d.name = name;
    std::string why;
    if (device().create_image(d, &i.img, &why) == VK_SUCCESS) return true;
    NXLOG_E(kTag, "%s %ux%u: image not made (%s)", name, e.width, e.height, why.c_str());
    i = Img();
    return false;
}

// The model is released once the GPU has run every submission that may use it, on the render thread, where NGX is called for DLSS too.
void drop_feature(State& s) {
    s.history = false;
    if (!s.feature.handle && !s.feature.params) return;
    auto done = std::make_shared<bool>(false);
    s.retiring = done;
    gpu::defer_destroy([f = s.feature, done]() mutable {
        extras::ngx_nr_release(f);
        *done = true;
    });
    s.feature = {};
}
void drop_all(State& s) {
    drop_feature(s);
    for (Img* i : {&s.exposure, &s.color, &s.depth, &s.motion, &s.output}) drop_image(*i);
    s.net = 0;
    s.off_ms = 0;
}
bool holds(const State& s) { return s.feature.params || s.exposure.img; }

// It stays off until the player turns it off and on again, or the next start.
bool stop(State& s, Issue why, const char* what, uint32_t result = 0) {
    if (result) NXLOG_W(kTag, "%s (%#x). %s", what, result, dlss_nr::message(why));
    else NXLOG_W(kTag, "%s. %s", what, dlss_nr::message(why));
    g_issue.store(why);
    g_running.store(false);
    drop_all(s);
    return false;
}

bool make_pipelines(State& s) {
    if (s.composite) return true;
    const VkDevice d = device().device();
    VkSamplerCreateInfo sci = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (!s.sampler && vkCreateSampler(d, &sci, nullptr, &s.sampler) != VK_SUCCESS) return false;
    if (!s.set_layout) {
        VkDescriptorSetLayoutBinding b[kBindings] = {};
        for (uint32_t i = 0; i < kBindings; ++i)
            b[i] = {i, i < kSamplers ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
        VkDescriptorSetLayoutCreateInfo li = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        li.bindingCount = kBindings;
        li.pBindings = b;
        if (vkCreateDescriptorSetLayout(d, &li, nullptr, &s.set_layout) != VK_SUCCESS) return false;
    }
    if (!s.layout) {
        const VkPushConstantRange range = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(Push)};
        VkPipelineLayoutCreateInfo pli = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pli.setLayoutCount = 1;
        pli.pSetLayouts = &s.set_layout;
        pli.pushConstantRangeCount = 1;
        pli.pPushConstantRanges = &range;
        if (vkCreatePipelineLayout(d, &pli, nullptr, &s.layout) != VK_SUCCESS) return false;
    }
    auto make = [&](const uint32_t* code, size_t bytes, VkPipeline* out) {
        if (*out) return true;
        VkShaderModuleCreateInfo mi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        mi.codeSize = bytes;
        mi.pCode = code;
        VkShaderModule mod = VK_NULL_HANDLE;
        if (vkCreateShaderModule(d, &mi, nullptr, &mod) != VK_SUCCESS) return false;
        VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, mod, "main", nullptr};
        ci.layout = s.layout;
        const VkResult r = vkCreateComputePipelines(d, VK_NULL_HANDLE, 1, &ci, nullptr, out);
        vkDestroyShaderModule(d, mod, nullptr);
        return r == VK_SUCCESS;
    };
    return make(kNrMeterComp, sizeof kNrMeterComp, &s.meter) && make(kNrPrepareComp, sizeof kNrPrepareComp, &s.prepare) &&
           make(kNrCompositeComp, sizeof kNrCompositeComp, &s.composite);   // last: make_pipelines looks at it
}

struct Bind {
    uint32_t binding;
    VkImageView view;
};
bool dispatch(Frame& f, State& s, VkPipeline pipe, const Push& p, std::initializer_list<Bind> binds, uint32_t w, uint32_t h) {
    const VkDescriptorSet set = f.alloc_set(s.set_layout);
    if (!set) return false;
    VkDescriptorImageInfo ii[kBindings];
    VkWriteDescriptorSet wr[kBindings];
    uint32_t n = 0;
    for (const Bind& b : binds) {
        const bool sampled = b.binding < kSamplers;
        ii[n] = {sampled ? s.sampler : VK_NULL_HANDLE, b.view, VK_IMAGE_LAYOUT_GENERAL};
        wr[n] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        wr[n].dstSet = set;
        wr[n].dstBinding = b.binding;
        wr[n].descriptorCount = 1;
        wr[n].descriptorType = sampled ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        wr[n].pImageInfo = &ii[n];
        ++n;
    }
    vkUpdateDescriptorSets(device().device(), n, wr, 0, nullptr);
    vkCmdBindPipeline(f.cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
    vkCmdBindDescriptorSets(f.cb, VK_PIPELINE_BIND_POINT_COMPUTE, s.layout, 0, 1, &set, 0, nullptr);
    vkCmdPushConstants(f.cb, s.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof p, &p);
    vkCmdDispatch(f.cb, (w + 7) / 8, (h + 7) / 8, 1);
    gpu::memory_barrier(f.cb);
    gpu::counters().dispatches.fetch_add(1, std::memory_order_relaxed);
    return true;
}

extras::NgxNrImage ngx(const Img& i) { return {i.img.image, i.img.view, i.img.format, i.img.extent.width, i.img.extent.height}; }

// Everything that has to be true before the model is made, looked at in turn; each answer is kept.
bool ready(State& s) {
    if (s.asked) return true;
    if (!extras::temporal_dlss_started()) return false;   // DLSS was not set up when the game started: the menu's line says so
    const VkPhysicalDeviceProperties& p = device().properties();
    if (!dlss_nr::gpu_may_run(p.vendorID, p.deviceID)) return stop(s, Issue::WrongGpu, "this GPU is not one DLSS 5 runs on");
    std::wstring path;
    if (!extras::dlss_nr_file(&path)) return stop(s, Issue::NoFile, "NVIDIA's DLSS 5 file was not found");
    const int sig = g_signed.load();
    if (sig == 0) {   // the file is some hundred MB, so it is read on a thread of its own
        g_signed.store(1);
        g_issue.store(Issue::Checking);
        std::thread([path] { g_signed.store(extras::dlss_nr_file_signed(path) ? 2 : 3); }).detach();
        return false;
    }
    if (sig == 1) return false;
    if (sig == 3) {
        g_signed.store(0);   // the player may replace the file, then turn DLSS 5 off and on
        return stop(s, Issue::NotSigned, "NVIDIA's DLSS 5 file was refused");
    }
    g_issue.store(Issue::None);   // no longer Checking
    switch (extras::ngx_nr_core()) {
        case extras::NgxNrCore::Ready: break;
        case extras::NgxNrCore::NotLoaded:   // Streamline loads it; not there after some seconds of DLSS, it never will be
            if (++s.core_tries < 600) return false;
            return stop(s, Issue::NoNgx, "NVIDIA's NGX is not running");
        case extras::NgxNrCore::NoExports: return stop(s, Issue::NoNgx, "NVIDIA's NGX lacks functions");
        default: return stop(s, Issue::NoFeature, "NVIDIA's NGX is not the one expected");
    }
    extras::NgxNrCaps caps;
    extras::ngx_nr_caps(&caps);
    if (const Issue i = dlss_nr::capability(caps.queried, caps.available, caps.init_result, caps.needs_driver); i != Issue::None)
        return stop(s, i, "NVIDIA does not offer DLSS 5 here", caps.init_result);
    s.asked = true;
    return true;
}

}  // namespace

bool dlss_nr_wanted() {
    if (!g_generation.load(std::memory_order_acquire)) load_settings();
    if (!g_on.load(std::memory_order_relaxed) || g_closing.load()) return false;
    State& s = st();
    if (const uint32_t g = g_generation.load(std::memory_order_acquire); g != s.generation) {
        std::lock_guard<std::mutex> lk(g_mu);
        s.set = g_settings;
        s.generation = g_generation.load();
    }
    if (g_turned_on.exchange(false)) {
        NXLOG_I(kTag, "DLSS 5 on (experimental)");
        g_issue.store(Issue::None);
        s.asked = false;
        s.core_tries = 0;
    }
    const Issue i = g_issue.load(std::memory_order_relaxed);
    if (i != Issue::None && i != Issue::Checking) return false;
    return ready(s);
}

void dlss_nr_idle() {
    State& s = st();
    g_running.store(false, std::memory_order_relaxed);
    s.history = false;
    if (!holds(s)) return;
    const int64_t now = now_ms();
    if (!s.off_ms) s.off_ms = now;
    if (now - s.off_ms < 2000) return;   // off and on again keeps the model
    NXLOG_I(kTag, "DLSS 5 off: the model and its images are let go after %llu frames", static_cast<unsigned long long>(s.evals));
    drop_all(s);
}

void dlss_nr_upscaler_failed() {
    State& s = st();
    if (s.feature.handle) stop(s, Issue::UpscalerFailed, "DLSS failed while DLSS 5's model was in video memory");
}

bool dlss_nr_run(Frame& f, const DlssNrFrame& in) {
    State& s = st();
    const int64_t now = now_ms();
    s.off_ms = 0;
    if (s.net != in.net && s.net && now - s.net_ms < 250) return false;   // one network at a time: a second one running beside it keeps DLSS's picture
    const bool other = s.net != in.net;
    s.net = in.net;
    s.net_ms = now;
    if (s.retiring) {   // the last model's memory comes back before the next one is made
        if (!*s.retiring) return false;
        s.retiring.reset();
    }
    const VkExtent2D full{in.picture->extent.width, in.picture->extent.height};
    if (!make_pipelines(s)) return stop(s, Issue::Failed, "its pipelines could not be made");
    const bool resized = full.width != s.full.width || full.height != s.full.height;
    if (s.feature.handle && (resized || (s.edits.due(s.set.model, now) && s.evals - s.made_at >= 32))) {
        drop_feature(s);
        g_running.store(false, std::memory_order_relaxed);
        return false;
    }
    const VkExtent2D size = s.feature.handle ? s.size : VkExtent2D{dlss_nr::extent(full.width, s.set.model.scale), dlss_nr::extent(full.height, s.set.model.scale)};
    if (!ensure(s.exposure, {1, 1}, VK_FORMAT_R32_SFLOAT, "dlss5 exposure") || !ensure(s.color, size, VK_FORMAT_R16G16B16A16_SFLOAT, "dlss5 colour") ||
        !ensure(s.depth, size, VK_FORMAT_R32_SFLOAT, "dlss5 depth") || !ensure(s.motion, size, VK_FORMAT_R16G16_SFLOAT, "dlss5 motion") ||
        !ensure(s.output, size, VK_FORMAT_R16G16B16A16_SFLOAT, "dlss5 output"))
        return stop(s, Issue::OutOfMemory, "its images could not be made");
    g_last_serial.store(f.serial);   // before the look at g_closing: the exit sets that one, then reads this one
    if (g_closing.load()) return false;
    const bool fresh_exposure = !s.exposure.init;
    for (Img* i : {&s.exposure, &s.color, &s.depth, &s.motion, &s.output}) {
        if (i->init) continue;
        gpu::image_barrier(f.cb, i->img.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1);
        i->init = true;
    }
    if (!s.feature.handle) {
        const dlss_nr::Model m = s.set.model;
        extras::NgxNrCreate c;
        c.width = size.width;
        c.height = size.height;
        c.intensity = m.intensity;
        c.structure = m.structure;
        c.tone = m.tone;
        c.skin = m.skin;
        c.style = m.style;
        c.preset = m.preset;
        c.skin_mask = m.skin_mask;
        gpu::memory_barrier(f.cb);
        const auto t0 = std::chrono::steady_clock::now();
        set_before_exit_process(&backend_dlss5_exit);
        const uint32_t r = extras::ngx_nr_create(f.cb, c, &s.feature);
        gpu::memory_barrier(f.cb);
        if (dlss_nr::ngx_failed(r)) return stop(s, dlss_nr::failure(r), "NVIDIA's model could not be made", r);
        s.size = size;
        s.full = full;
        s.edits.made(m, now);
        s.made_at = s.evals;
        s.history = false;
        NXLOG_I(kTag, "NVIDIA's model made at %ux%u for a %ux%u picture (%.1f ms): style %d, preset %d, intensity %.2f, structure %.2f, tone %.2f, "
                      "skin %.2f, skin mask %d", size.width, size.height, full.width, full.height,
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count(), m.style, m.preset, static_cast<double>(m.intensity),
                static_cast<double>(m.structure), static_cast<double>(m.tone), static_cast<double>(m.skin), m.skin_mask ? 1 : 0);
    }
    const bool reset = in.reset || other || !s.history;
    Push p = {};
    p.full[0] = static_cast<int32_t>(full.width);
    p.full[1] = static_cast<int32_t>(full.height);
    p.size[0] = static_cast<int32_t>(size.width);
    p.size[1] = static_cast<int32_t>(size.height);
    p.render[0] = static_cast<int32_t>(in.depth->extent.width);
    p.render[1] = static_cast<int32_t>(in.depth->extent.height);
    p.detail = s.set.blend.detail;
    p.color = s.set.blend.color;
    p.guard = s.set.blend.guard;
    p.exposure = s.set.blend.exposure;
    p.blend = 1.0f - std::exp(-in.frame_ms / 300.0f);   // the eye's pace: most of a change in a third of a second
    p.flags = (reset || fresh_exposure ? kReset : 0) | (in.depth_inverted ? kDepthInverted : 0);
    gpu::memory_barrier(f.cb);
    if (!dispatch(f, s, s.meter, p, {{0, in.picture->view}, {6, s.exposure.img.view}}, 1, 1) ||
        !dispatch(f, s, s.prepare, p,
                  {{0, in.picture->view}, {1, in.depth->view}, {2, in.motion->view}, {3, s.exposure.img.view}, {6, s.color.img.view}, {7, s.depth.img.view},
                   {8, s.motion.img.view}},
                  size.width, size.height)) {
        s.history = false;   // no descriptor set this frame: DLSS's picture
        return false;
    }
    extras::NgxNrEval e;
    e.color = ngx(s.color);
    e.depth = ngx(s.depth);
    e.motion = ngx(s.motion);
    e.output = ngx(s.output);
    e.reset = reset;
    const uint32_t r = extras::ngx_nr_evaluate(f.cb, s.feature, e);
    gpu::memory_barrier(f.cb);
    if (dlss_nr::ngx_failed(r)) return stop(s, dlss_nr::failure(r), "NVIDIA's model failed", r);
    s.history = true;
    if (!dispatch(f, s, s.composite, p, {{3, s.exposure.img.view}, {4, s.color.img.view}, {5, s.output.img.view}, {6, in.picture->view}}, full.width, full.height))
        return false;
    g_running.store(true, std::memory_order_relaxed);
    if (++s.evals == 1) NXLOG_I(kTag, "DLSS 5 runs: after DLSS, before the post effects and the HUD");
    return true;
}

void dlss_nr_shutdown() {
    State& s = st();
    extras::ngx_nr_release(s.feature);
    const VkDevice d = device().device();
    for (Img* i : {&s.exposure, &s.color, &s.depth, &s.motion, &s.output})
        if (i->img) device().destroy_image(i->img);
    for (VkPipeline p : {s.meter, s.prepare, s.composite})
        if (p) vkDestroyPipeline(d, p, nullptr);
    if (s.layout) vkDestroyPipelineLayout(d, s.layout, nullptr);
    if (s.set_layout) vkDestroyDescriptorSetLayout(d, s.set_layout, nullptr);
    if (s.sampler) vkDestroySampler(d, s.sampler, nullptr);
    s = State();
    g_running.store(false);
}

}  // namespace nxrt::nvn::be

namespace nxrt::nvn {

bool backend_dlss5_offered() {
    using namespace be;
    if (!gpu::active()) return false;
    static const bool gpu_ok = dlss_nr::gpu_may_run(device().properties().vendorID, device().properties().deviceID);
    if (!gpu_ok) return false;
    static bool there = false;
    static int64_t looked = -10000;
    if (const int64_t now = now_ms(); now - looked >= 1000) {   // the menu asks at every drawing
        looked = now;
        there = extras::dlss_nr_file();
    }
    return there;
}

void backend_dlss5_reload() { be::load_settings(); }

const char* backend_dlss5_status() {
    using namespace be;
    if (!g_generation.load()) load_settings();   // no DLSS picture yet in this run
    if (!g_on.load()) return "DLSS 5 is off.";
    if (const Issue i = g_issue.load(); i != Issue::None) return dlss_nr::message(i);
    if (g_running.load()) return "DLSS 5 is running.";
    return extras::temporal_dlss_started() ? "DLSS 5 starts with the next DLSS picture." : dlss_nr::message(Issue::NeedsDlss);
}

void backend_dlss5_exit() {
    using namespace be;
    g_closing.store(true);
    uint64_t last = g_last_serial.load();
    if (!last || !gpu::active()) return;
    // On the render thread (the menu's Quit) a batch it has not submitted yet never will be: there is nothing of it to wait for.
    if (gpu::on_render_thread()) last = std::min(last, gpu::flushed_serial());
    const int64_t t0 = now_ms();
    while (!gpu::serial_done(last) && now_ms() - t0 < 1000) Sleep(2);
}

}  // namespace nxrt::nvn
