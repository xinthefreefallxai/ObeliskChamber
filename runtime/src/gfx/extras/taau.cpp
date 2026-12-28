// SPDX-License-Identifier: GPL-3.0-or-later
// The built-in temporal upscaler of the NVN2 DLSS API (taau.h).
#include "extras/taau.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <mutex>
#include <string>

#include "nxrt/gfx.h"
#include "nxrt/log.h"
#include "nxrt/config.h"

namespace nxrt::extras {
namespace {

constexpr const char* kTag = "taau";

#include "extras/taau_shaders.inc"

struct TaauPush {
    float in_size[2], in_base[2], out_size[2], jitter[2], mv_scale[2], mv_offset[2];
    float depth_base[2], depth_ratio[2], mv_base[2], mv_ratio[2], mask_base[2], mask_ratio[2];
    uint32_t flags;
    float max_weight;
    float exposure, white, peak;          // of the exposed one alone
};
static_assert(sizeof(TaauPush) == 116, "push block of taau.comp");
constexpr uint32_t kTaauPushBytes = offsetof(TaauPush, exposure);

struct PrepPush {
    float in_size[2], in_base[2], mv_scale[2], mv_offset[2], depth_base[2], depth_ratio[2], mv_base[2], mv_ratio[2];
};
static_assert(sizeof(PrepPush) == 64, "push block of taau_prep.comp");

constexpr uint32_t kReset = 1, kDepthInverted = 2, kMotionOut = 4, kMask = 8, kSpatial = 16, kRunning = 32;

std::mutex g_mu;
Taau* g_inst = nullptr;
VkDevice g_inst_dev = VK_NULL_HANDLE;
bool g_failed = false;

void copy2(float* d, const float* s) {
    d[0] = s[0];
    d[1] = s[1];
}

bool make_layout(VkDevice d, uint32_t samplers, uint32_t images, uint32_t buffers, VkDescriptorSetLayout* out) {
    VkDescriptorSetLayoutBinding b[8] = {};
    const uint32_t n = samplers + images + buffers;
    for (uint32_t i = 0; i < n; ++i) {
        b[i].binding = i;
        b[i].descriptorType = i < samplers ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : i < samplers + images ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        b[i].descriptorCount = 1;
        b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo li = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    li.bindingCount = n;
    li.pBindings = b;
    return vkCreateDescriptorSetLayout(d, &li, nullptr, out) == VK_SUCCESS;
}

bool make_pipe(VkDevice d, VkDescriptorSetLayout sl, uint32_t push, const uint32_t* code, size_t code_size, VkPipelineLayout* pl, VkPipeline* pipe) {
    VkPushConstantRange pcr = {VK_SHADER_STAGE_COMPUTE_BIT, 0, push};
    VkPipelineLayoutCreateInfo pli = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pli.setLayoutCount = 1;
    pli.pSetLayouts = &sl;
    pli.pushConstantRangeCount = 1;
    pli.pPushConstantRanges = &pcr;
    if (vkCreatePipelineLayout(d, &pli, nullptr, pl) != VK_SUCCESS) return false;
    VkShaderModuleCreateInfo mi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    mi.codeSize = code_size;
    mi.pCode = code;
    VkShaderModule mod = VK_NULL_HANDLE;
    if (vkCreateShaderModule(d, &mi, nullptr, &mod) != VK_SUCCESS) return false;
    VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, mod, "main", nullptr};
    ci.layout = *pl;
    const VkResult r = vkCreateComputePipelines(d, VK_NULL_HANDLE, 1, &ci, nullptr, pipe);
    vkDestroyShaderModule(d, mod, nullptr);
    return r == VK_SUCCESS;
}

}  // namespace

Taau* Taau::get(gfx::Device& dev) {
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_inst && g_inst_dev == dev.device()) return g_inst;
    if (g_failed && g_inst_dev == dev.device()) return nullptr;
    if (g_inst) {   // another device (tests): the old one is gone with its device
        delete g_inst;
        g_inst = nullptr;
    }
    g_inst_dev = dev.device();
    g_failed = false;
    auto* t = new Taau(dev);
    if (!t->init()) {
        t->destroy();
        delete t;
        g_failed = true;
        NXLOG_E(kTag, "the upscaler's pipelines could not be made: the DLSS pass leaves its output untouched");
        return nullptr;
    }
    g_inst = t;
    return t;
}

void Taau::shutdown() {
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_inst) {
        g_inst->destroy();
        delete g_inst;
    }
    g_inst = nullptr;
    g_inst_dev = VK_NULL_HANDLE;
    g_failed = false;
}

bool Taau::init() {
    VkDevice d = dev_->device();
    VkSamplerCreateInfo sci = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = sci.minFilter = VK_FILTER_NEAREST;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.maxLod = 0.0f;
    if (vkCreateSampler(d, &sci, nullptr, &nearest_) != VK_SUCCESS) return false;
    sci.magFilter = sci.minFilter = VK_FILTER_LINEAR;
    if (vkCreateSampler(d, &sci, nullptr, &linear_) != VK_SUCCESS) return false;

    if (!make_layout(d, 5, 1, 0, &set_layout_) || !make_layout(d, 3, 3, 0, &prep_set_layout_)) return false;

    if (!make_pipe(d, set_layout_, kTaauPushBytes, kTaauComp, sizeof(kTaauComp), &layout_, &pipe_) ||
        !make_pipe(d, prep_set_layout_, sizeof(PrepPush), kTaauPrepComp, sizeof(kTaauPrepComp), &prep_layout_, &prep_pipe_))
        return false;
    // [dlss] sdk_direct_inputs = on or all (built only then; `all` uses it when the colour cannot be tagged directly; without it that switch keeps the full prep pass)
    std::string direct = nxrt::config_get_str("dlss", "sdk_direct_inputs", "off");
    for (char& ch : direct) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    const bool want_color = direct == "1" || direct == "on" || direct == "true" || direct == "yes" || direct == "all";
    if (want_color && !init_prep_color()) NXLOG_W(kTag, "the colour-only input pass could not be made: [dlss] sdk_direct_inputs keeps the full pass");
    return true;
}

bool Taau::init_prep_color() {
    VkDevice d = dev_->device();
    if (make_pipe(d, prep_set_layout_, sizeof(PrepPush), kTaauPrepColorComp, sizeof(kTaauPrepColorComp), &prep_color_layout_, &prep_color_pipe_)) return true;
    if (prep_color_pipe_) vkDestroyPipeline(d, prep_color_pipe_, nullptr);
    if (prep_color_layout_) vkDestroyPipelineLayout(d, prep_color_layout_, nullptr);
    prep_color_pipe_ = VK_NULL_HANDLE;
    prep_color_layout_ = VK_NULL_HANDLE;
    prep_color_failed_ = true;
    return false;
}

bool Taau::make_prep_color() {
    std::lock_guard<std::mutex> lk(g_mu);
    if (prep_color_pipe_ || prep_color_failed_) return prep_color_pipe_ != VK_NULL_HANDLE;
    if (init_prep_color()) return true;
    NXLOG_W(kTag, "the colour-only input pass could not be made: the upscalers get copies of our own depth and motion");
    return false;
}

bool Taau::exposed() {
    std::lock_guard<std::mutex> lk(g_mu);
    if (exposed_pipe_ || exposed_failed_) return exposed_pipe_ != VK_NULL_HANDLE;
    if (make_layout(dev_->device(), 5, 1, 1, &exposed_set_layout_) &&
        make_pipe(dev_->device(), exposed_set_layout_, sizeof(TaauPush), kTaauExposedComp, sizeof(kTaauExposedComp), &exposed_layout_, &exposed_pipe_))
        return true;
    drop_exposed();
    exposed_failed_ = true;
    NXLOG_W(kTag, "the pass that knows the picture's white could not be made: the plain one takes its place, small lights and running drops lose some of their light");
    return false;
}

void Taau::drop_exposed() {
    VkDevice d = dev_->device();
    if (exposed_pipe_) vkDestroyPipeline(d, exposed_pipe_, nullptr);
    if (exposed_layout_) vkDestroyPipelineLayout(d, exposed_layout_, nullptr);
    if (exposed_set_layout_) vkDestroyDescriptorSetLayout(d, exposed_set_layout_, nullptr);
    exposed_pipe_ = VK_NULL_HANDLE;
    exposed_layout_ = VK_NULL_HANDLE;
    exposed_set_layout_ = VK_NULL_HANDLE;
}

void Taau::destroy() {
    VkDevice d = dev_->device();
    drop_exposed();
    if (pipe_) vkDestroyPipeline(d, pipe_, nullptr);
    if (prep_pipe_) vkDestroyPipeline(d, prep_pipe_, nullptr);
    if (prep_color_pipe_) vkDestroyPipeline(d, prep_color_pipe_, nullptr);
    if (prep_color_layout_) vkDestroyPipelineLayout(d, prep_color_layout_, nullptr);
    prep_color_pipe_ = VK_NULL_HANDLE;
    prep_color_layout_ = VK_NULL_HANDLE;
    if (layout_) vkDestroyPipelineLayout(d, layout_, nullptr);
    if (prep_layout_) vkDestroyPipelineLayout(d, prep_layout_, nullptr);
    if (set_layout_) vkDestroyDescriptorSetLayout(d, set_layout_, nullptr);
    if (prep_set_layout_) vkDestroyDescriptorSetLayout(d, prep_set_layout_, nullptr);
    if (nearest_) vkDestroySampler(d, nearest_, nullptr);
    if (linear_) vkDestroySampler(d, linear_, nullptr);
    pipe_ = prep_pipe_ = VK_NULL_HANDLE;
    layout_ = prep_layout_ = VK_NULL_HANDLE;
    set_layout_ = prep_set_layout_ = VK_NULL_HANDLE;
    nearest_ = linear_ = VK_NULL_HANDLE;
}

void Taau::record(VkCommandBuffer cb, VkDescriptorSet set, const TaauFrame& f) {
    // an absent mask binds the colour view (valid, never read: the mask flag is off)
    const VkImageView mask = f.mask ? f.mask : f.color;
    const VkImageLayout mask_layout = f.mask ? f.mask_layout : f.color_layout;
    const VkDescriptorImageInfo ii[6] = {{nearest_, f.color, f.color_layout},
                                         {nearest_, f.depth, f.depth_layout},
                                         {nearest_, f.motion, f.motion_layout},
                                         {nearest_, mask, mask_layout},
                                         {linear_, f.history_in, VK_IMAGE_LAYOUT_GENERAL},
                                         {VK_NULL_HANDLE, f.history_out, VK_IMAGE_LAYOUT_GENERAL}};
    const bool exposed = f.exposure_buffer != VK_NULL_HANDLE;
    const VkDescriptorBufferInfo bi = {f.exposure_buffer, 0, sizeof(float)};
    VkWriteDescriptorSet w[7];
    for (uint32_t i = 0; i < 6; ++i) {
        w[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w[i].dstSet = set;
        w[i].dstBinding = i;
        w[i].descriptorCount = 1;
        w[i].descriptorType = i < 5 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        w[i].pImageInfo = &ii[i];
    }
    if (exposed) w[6] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 6, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &bi, nullptr};
    vkUpdateDescriptorSets(dev_->device(), exposed ? 7 : 6, w, 0, nullptr);
    TaauPush p = {};
    copy2(p.in_size, f.in_size);
    copy2(p.in_base, f.in_base);
    p.out_size[0] = static_cast<float>(f.out.width);
    p.out_size[1] = static_cast<float>(f.out.height);
    copy2(p.jitter, f.jitter);
    copy2(p.mv_scale, f.mv_scale);
    copy2(p.mv_offset, f.mv_offset);
    copy2(p.depth_base, f.depth_base);
    copy2(p.depth_ratio, f.depth_ratio);
    copy2(p.mv_base, f.mv_base);
    copy2(p.mv_ratio, f.mv_ratio);
    copy2(p.mask_base, f.mask_base);
    copy2(p.mask_ratio, f.mask_ratio);
    p.flags = (f.reset ? kReset : 0) | (f.depth_inverted ? kDepthInverted : 0) | (f.mv_output_res ? kMotionOut : 0) | (f.mask ? kMask : 0) |
              (f.spatial ? kSpatial : 0) | (f.running ? kRunning : 0);
    p.max_weight = f.max_weight > 1.0f ? f.max_weight : 1.0f;
    p.exposure = f.exposure;
    p.white = f.white;
    p.peak = std::max(f.peak, f.white);
    const VkPipelineLayout layout = exposed ? exposed_layout_ : layout_;
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, exposed ? exposed_pipe_ : pipe_);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, nullptr);
    vkCmdPushConstants(cb, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, exposed ? sizeof p : kTaauPushBytes, &p);
    vkCmdDispatch(cb, (f.out.width + 7) / 8, (f.out.height + 7) / 8, 1);
}

void Taau::record_prep(VkCommandBuffer cb, VkDescriptorSet set, const TaauPrepFrame& f) {
    const VkDescriptorImageInfo ii[6] = {{nearest_, f.color, f.color_layout},
                                         {nearest_, f.depth, f.depth_layout},
                                         {nearest_, f.motion, f.motion_layout},
                                         {VK_NULL_HANDLE, f.out_color, VK_IMAGE_LAYOUT_GENERAL},
                                         {VK_NULL_HANDLE, f.out_depth, VK_IMAGE_LAYOUT_GENERAL},
                                         {VK_NULL_HANDLE, f.out_motion, VK_IMAGE_LAYOUT_GENERAL}};
    VkWriteDescriptorSet w[6];
    for (uint32_t i = 0; i < 6; ++i) {
        w[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w[i].dstSet = set;
        w[i].dstBinding = i;
        w[i].descriptorCount = 1;
        w[i].descriptorType = i < 3 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        w[i].pImageInfo = &ii[i];
    }
    vkUpdateDescriptorSets(dev_->device(), 6, w, 0, nullptr);
    PrepPush p = {};
    copy2(p.in_size, f.in_size);
    copy2(p.in_base, f.in_base);
    copy2(p.mv_scale, f.mv_scale);
    copy2(p.mv_offset, f.mv_offset);
    copy2(p.depth_base, f.depth_base);
    copy2(p.depth_ratio, f.depth_ratio);
    copy2(p.mv_base, f.mv_base);
    copy2(p.mv_ratio, f.mv_ratio);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, prep_pipe_);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, prep_layout_, 0, 1, &set, 0, nullptr);
    vkCmdPushConstants(cb, prep_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof p, &p);
    const uint32_t w0 = static_cast<uint32_t>(f.in_size[0]), h0 = static_cast<uint32_t>(f.in_size[1]);
    vkCmdDispatch(cb, (w0 + 7) / 8, (h0 + 7) / 8, 1);
}

bool Taau::record_prep_color(VkCommandBuffer cb, VkDescriptorSet set, const TaauPrepFrame& f) {
    if (!prep_color_pipe_) return false;
    const VkDescriptorImageInfo ii[2] = {{nearest_, f.color, f.color_layout}, {VK_NULL_HANDLE, f.out_color, VK_IMAGE_LAYOUT_GENERAL}};
    VkWriteDescriptorSet w[2];
    for (uint32_t i = 0; i < 2; ++i) {
        w[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w[i].dstSet = set;
        w[i].dstBinding = i == 0 ? 0 : 3;   // bindings 1, 2, 4 and 5 of the set are not used by this shader
        w[i].descriptorCount = 1;
        w[i].descriptorType = i == 0 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        w[i].pImageInfo = &ii[i];
    }
    vkUpdateDescriptorSets(dev_->device(), 2, w, 0, nullptr);
    PrepPush p = {};
    copy2(p.in_size, f.in_size);
    copy2(p.in_base, f.in_base);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, prep_color_pipe_);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, prep_color_layout_, 0, 1, &set, 0, nullptr);
    vkCmdPushConstants(cb, prep_color_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof p, &p);
    const uint32_t w0 = static_cast<uint32_t>(f.in_size[0]), h0 = static_cast<uint32_t>(f.in_size[1]);
    vkCmdDispatch(cb, (w0 + 7) / 8, (h0 + 7) / 8, 1);
    return true;
}

}  // namespace nxrt::extras
