// SPDX-License-Identifier: GPL-3.0-or-later
// Output pass (output_pass.h).
#include "extras/output_pass.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

#include "nxrt/log.h"
#include "vk_gauges.h"

namespace nxrt::extras {
namespace {
constexpr const char* kTag = "outpass";

#include "extras/extras_shaders.inc"

struct EncodePush {
    float pic[4];     // picture rectangle in destination UV: x, y, w, h
    float crop[4];    // source crop in texels: x, y, w, h
    float src[4];     // whole source size, z = flip
    float p[4];       // x = mode, y = paper white nits, z = peak nits, w = 1: apply the picture controls
    float adj[4];     // picture controls: contrast, saturation, black, gamma
    float g[4];       // x = SDR display gamma for HDR output (0 = the sRGB curve), y = scene gain of this frame, z = gamut expansion (0), w = dither step (0)
    float cb[4];      // colour-blind filter: x = type (0 off, 1 protanopia, 2 deuteranopia, 3 tritanopia), y = strength 0..1
};
static_assert(sizeof(EncodePush) <= 128, "push constants: 128 bytes is the minimum every Vulkan device offers");
struct FlashPush {
    float crop[4];   // source crop in texels: x, y, w, h
    float src[4];    // whole source size, z = mode, w = 1: PQ source
    float p[4];      // x = seconds since the last update, y = paper white nits, z = event count that starts limiting, w = 1: reset
};
constexpr VkDeviceSize kFlashStateBytes = (4 + 144) * sizeof(float);   // kFlashLimitComp's FlashState
VkShaderModule make_module(VkDevice d, const uint32_t* code, size_t bytes) {
    VkShaderModuleCreateInfo mi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    mi.codeSize = bytes;
    mi.pCode = code;
    VkShaderModule m = VK_NULL_HANDLE;
    if (vkCreateShaderModule(d, &mi, nullptr, &m) != VK_SUCCESS) return VK_NULL_HANDLE;
    vk_gauge_shader_modules().add(1);
    return m;
}

}  // namespace

bool OutputPass::init(gfx::Device& dev) {
    if (dev_) return true;
    dev_ = &dev;
    VkDevice d = dev.device();
    auto fail = [&](const char* what) {
        NXLOG_E(kTag, "%s failed", what);
        shutdown();
        return false;
    };

    VkSamplerCreateInfo sci = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = sci.minFilter = VK_FILTER_LINEAR;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    sci.addressModeU = sci.addressModeV = sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.maxLod = 0.0f;
    if (vkCreateSampler(d, &sci, nullptr, &linear_) != VK_SUCCESS) return fail("linear sampler");
    vk_gauge_samplers().add(1);
    sci.magFilter = sci.minFilter = VK_FILTER_NEAREST;
    if (vkCreateSampler(d, &sci, nullptr, &nearest_) != VK_SUCCESS) return fail("nearest sampler");
    vk_gauge_samplers().add(1);

    auto set_layout = [&](std::initializer_list<VkDescriptorSetLayoutBinding> b, VkDescriptorSetLayout* out) {
        std::vector<VkDescriptorSetLayoutBinding> v(b);
        VkDescriptorSetLayoutCreateInfo li = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        li.bindingCount = static_cast<uint32_t>(v.size());
        li.pBindings = v.data();
        const bool ok = vkCreateDescriptorSetLayout(d, &li, nullptr, out) == VK_SUCCESS;
        if (ok) vk_gauge_descriptor_set_layouts().add(1);
        return ok;
    };
    auto pipe_layout = [&](VkDescriptorSetLayout sl, VkShaderStageFlags stages, uint32_t push, VkPipelineLayout* out) {
        VkPushConstantRange pcr = {stages, 0, push};
        VkPipelineLayoutCreateInfo li = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        li.setLayoutCount = 1;
        li.pSetLayouts = &sl;
        li.pushConstantRangeCount = 1;
        li.pPushConstantRanges = &pcr;
        const bool ok = vkCreatePipelineLayout(d, &li, nullptr, out) == VK_SUCCESS;
        if (ok) vk_gauge_pipeline_layouts().add(1);
        return ok;
    };
    if (!set_layout({{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
                     {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr}},
                    &enc_set_layout_))
        return fail("encode set layout");
    if (!pipe_layout(enc_set_layout_, VK_SHADER_STAGE_FRAGMENT_BIT, sizeof(EncodePush), &enc_layout_)) return fail("encode pipeline layout");
    if (!set_layout({{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
                     {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}},
                    &flash_set_layout_)) {
        flash_set_layout_ = VK_NULL_HANDLE;
        NXLOG_W(kTag, "flash limiter set layout failed: [picture] flash_reduce does nothing");
    } else if (!pipe_layout(flash_set_layout_, VK_SHADER_STAGE_COMPUTE_BIT, sizeof(FlashPush), &flash_layout_)) {
        flash_layout_ = VK_NULL_HANDLE;
        NXLOG_W(kTag, "flash limiter pipeline layout failed: [picture] flash_reduce does nothing");
    }

    // the flash limiter's state: written only by kFlashLimitComp (its first run resets it), read by the encode only after that run. The
    // encode sets bind it too (binding 1), so it is needed for the output pass as a whole (a 592-byte buffer)
    if (dev.create_buffer(kFlashStateBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, gfx::MemoryUse::GpuOnly, &flash_buf_, "flash limiter state") != VK_SUCCESS)
        return fail("flash limiter state buffer");

    const VkDescriptorPoolSize ps[2] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2 * kSetRing}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2 * kSetRing}};
    VkDescriptorPoolCreateInfo dpi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpi.maxSets = 2 * kSetRing;
    dpi.poolSizeCount = 2;
    dpi.pPoolSizes = ps;
    if (vkCreateDescriptorPool(d, &dpi, nullptr, &pool_) != VK_SUCCESS) return fail("descriptor pool");
    vk_gauge_descriptor_pools().add(1);
    auto alloc_sets = [&](VkDescriptorSetLayout l, VkDescriptorSet* out) {
        VkDescriptorSetLayout ls[kSetRing];
        for (auto& x : ls) x = l;
        VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = pool_;
        ai.descriptorSetCount = kSetRing;
        ai.pSetLayouts = ls;
        if (vkAllocateDescriptorSets(d, &ai, out) != VK_SUCCESS) return false;
        vk_gauge_descriptor_sets().add(kSetRing);   // shutdown subtracts them only while [0] is set
        // binding 1 is always the state buffer
        const VkDescriptorBufferInfo bi = {flash_buf_.buffer, 0, kFlashStateBytes};
        VkWriteDescriptorSet w[kSetRing];
        for (uint32_t i = 0; i < kSetRing; ++i) {
            w[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            w[i].dstSet = out[i];
            w[i].dstBinding = 1;
            w[i].descriptorCount = 1;
            w[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            w[i].pBufferInfo = &bi;
        }
        vkUpdateDescriptorSets(d, kSetRing, w, 0, nullptr);
        return true;
    };
    if (!alloc_sets(enc_set_layout_, enc_sets_)) return fail("descriptor sets");
    // the flash limiter's own parts below are optional: a failure leaves flash_pipe_ null (flash_limit then does nothing), not the pass
    if (flash_layout_ && !alloc_sets(flash_set_layout_, flash_sets_)) {
        std::fill(std::begin(flash_sets_), std::end(flash_sets_), VK_NULL_HANDLE);
        NXLOG_W(kTag, "flash limiter descriptor sets failed: [picture] flash_reduce does nothing");
    }

    vs_ = make_module(d, kOutVert, sizeof kOutVert);
    fs_ = make_module(d, kOutEncodeFrag, sizeof kOutEncodeFrag);
    if (!vs_ || !fs_) return fail("encode shader modules");
    if (flash_sets_[0]) {
        VkShaderModule m = make_module(d, kFlashLimitComp, sizeof kFlashLimitComp);
        if (!m) NXLOG_W(kTag, "flash limiter shader module failed: [picture] flash_reduce does nothing");
        VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, m, "main", nullptr};
        ci.layout = flash_layout_;
        const VkResult r = m ? vkCreateComputePipelines(d, VK_NULL_HANDLE, 1, &ci, nullptr, &flash_pipe_) : VK_ERROR_INITIALIZATION_FAILED;
        if (m) {
            vkDestroyShaderModule(d, m, nullptr);
            vk_gauge_shader_modules().sub(1);
        }
        if (r != VK_SUCCESS) {
            flash_pipe_ = VK_NULL_HANDLE;
            if (m) NXLOG_W(kTag, "flash limiter pipeline failed: [picture] flash_reduce does nothing");
        } else {
            vk_gauge_pipelines().add(1);
        }
    }

    if (!fsr_.init(dev)) NXLOG_W(kTag, "FSR 1 is not available (its pipelines failed): the picture is scaled with the plain filter");
    return true;
}

void OutputPass::shutdown() {
    if (!dev_) return;
    VkDevice d = dev_->device();
    dev_->wait_idle();
    fsr_.shutdown();
    nis_.shutdown();
    nis_tried_ = false;
    for (auto& [f, p] : enc_pipes_)
        if (p) { vkDestroyPipeline(d, p, nullptr); vk_gauge_pipelines().sub(1); }
    enc_pipes_.clear();
    if (flash_pipe_) { vkDestroyPipeline(d, flash_pipe_, nullptr); vk_gauge_pipelines().sub(1); }
    if (flash_layout_) { vkDestroyPipelineLayout(d, flash_layout_, nullptr); vk_gauge_pipeline_layouts().sub(1); }
    if (flash_sets_[0]) vk_gauge_descriptor_sets().sub(kSetRing);
    if (flash_set_layout_) { vkDestroyDescriptorSetLayout(d, flash_set_layout_, nullptr); vk_gauge_descriptor_set_layouts().sub(1); }
    if (flash_buf_) dev_->destroy_buffer(flash_buf_);
    flash_pipe_ = VK_NULL_HANDLE;
    flash_layout_ = VK_NULL_HANDLE;
    flash_set_layout_ = VK_NULL_HANDLE;
    flash_buf_ = gfx::Buffer();
    std::fill(std::begin(flash_sets_), std::end(flash_sets_), VK_NULL_HANDLE);
    next_flash_ = 0;
    flash_last_ns_ = 0;
    flash_extent_ = {};
    flash_mode_ = -1;
    flash_pq_ = false;
    if (enc_layout_) { vkDestroyPipelineLayout(d, enc_layout_, nullptr); vk_gauge_pipeline_layouts().sub(1); }
    if (pool_) { vkDestroyDescriptorPool(d, pool_, nullptr); vk_gauge_descriptor_pools().sub(1); }
    if (enc_sets_[0]) vk_gauge_descriptor_sets().sub(kSetRing);
    if (enc_set_layout_) { vkDestroyDescriptorSetLayout(d, enc_set_layout_, nullptr); vk_gauge_descriptor_set_layouts().sub(1); }
    if (vs_) { vkDestroyShaderModule(d, vs_, nullptr); vk_gauge_shader_modules().sub(1); }
    if (fs_) { vkDestroyShaderModule(d, fs_, nullptr); vk_gauge_shader_modules().sub(1); }
    if (linear_) { vkDestroySampler(d, linear_, nullptr); vk_gauge_samplers().sub(1); }
    if (nearest_) { vkDestroySampler(d, nearest_, nullptr); vk_gauge_samplers().sub(1); }
    enc_layout_ = VK_NULL_HANDLE;
    pool_ = VK_NULL_HANDLE;
    enc_set_layout_ = VK_NULL_HANDLE;
    vs_ = fs_ = VK_NULL_HANDLE;
    linear_ = nearest_ = VK_NULL_HANDLE;
    std::fill(std::begin(enc_sets_), std::end(enc_sets_), VK_NULL_HANDLE);
    next_enc_ = 0;
    dev_ = nullptr;
}

VkPipeline OutputPass::encode_pipeline(VkFormat fmt) {
    auto it = enc_pipes_.find(fmt);
    if (it != enc_pipes_.end()) return it->second;
    VkPipelineShaderStageCreateInfo stages[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}, {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vs_;
    stages[0].pName = "main";
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fs_;
    stages[1].pName = "main";
    VkPipelineVertexInputStateCreateInfo vi = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia = {VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp = {VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs = {VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms = {VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState cba = {};
    cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    VkPipelineColorBlendStateCreateInfo cb = {VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    cb.attachmentCount = 1;
    cb.pAttachments = &cba;
    const VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo ds = {VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    ds.dynamicStateCount = 2;
    ds.pDynamicStates = dyn;
    VkPipelineRenderingCreateInfo pri = {VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    pri.colorAttachmentCount = 1;
    pri.pColorAttachmentFormats = &fmt;
    VkGraphicsPipelineCreateInfo gpi = {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &pri};
    gpi.stageCount = 2;
    gpi.pStages = stages;
    gpi.pVertexInputState = &vi;
    gpi.pInputAssemblyState = &ia;
    gpi.pViewportState = &vp;
    gpi.pRasterizationState = &rs;
    gpi.pMultisampleState = &ms;
    gpi.pColorBlendState = &cb;
    gpi.pDynamicState = &ds;
    gpi.layout = enc_layout_;
    VkPipeline p = VK_NULL_HANDLE;
    if (vkCreateGraphicsPipelines(dev_->device(), VK_NULL_HANDLE, 1, &gpi, nullptr, &p) != VK_SUCCESS) {
        NXLOG_E(kTag, "encode pipeline for format %d failed", static_cast<int>(fmt));
        p = VK_NULL_HANDLE;
    }
    if (p) vk_gauge_pipelines().add(1);
    enc_pipes_[fmt] = p;
    return p;
}

void OutputPass::encode(VkCommandBuffer cb, VkImageView dst_view, VkFormat dst_format, VkExtent2D dst_extent, VkImageView src, VkExtent2D src_extent, const int32_t crop_in[4],
                        bool keep_aspect, bool flip_y, int mode, float paper, float peak, VkImageLayout src_layout, const float* pic, float sdr_gamma, float gain,
                        int colour_blind, bool colour_blind_pq, float colour_blind_strength, bool flash) {
    VkPipeline pipe = encode_pipeline(dst_format);
    if (!pipe) return;
    const int32_t sw = static_cast<int32_t>(src_extent.width), sh = static_cast<int32_t>(src_extent.height);
    double cx = 0, cy = 0, cw = sw, ch = sh;
    if (crop_in && crop_in[2] > 0 && crop_in[3] > 0) {
        const int32_t x0 = std::clamp(crop_in[0], 0, sw - 1), y0 = std::clamp(crop_in[1], 0, sh - 1);
        const int32_t x1 = std::clamp(crop_in[0] + crop_in[2], x0 + 1, sw), y1 = std::clamp(crop_in[1] + crop_in[3], y0 + 1, sh);
        cx = x0;
        cy = y0;
        cw = x1 - x0;
        ch = y1 - y0;
    }
    const double dw = dst_extent.width, dh = dst_extent.height;
    double px = 0, py = 0, pw = dw, ph = dh;
    if (keep_aspect) {
        const double a = cw / ch, b = dw / dh;
        if (a > b) {
            pw = dw;
            ph = dw / a;
        } else {
            ph = dh;
            pw = dh * a;
        }
        px = (dw - pw) * 0.5;
        py = (dh - ph) * 0.5;
    }
    const bool nearest = std::fabs(pw - cw) < 1e-9 && std::fabs(ph - ch) < 1e-9;

    EncodePush pc = {};
    pc.pic[0] = static_cast<float>(px / dw);
    pc.pic[1] = static_cast<float>(py / dh);
    pc.pic[2] = static_cast<float>(pw / dw);
    pc.pic[3] = static_cast<float>(ph / dh);
    pc.crop[0] = static_cast<float>(cx);
    pc.crop[1] = static_cast<float>(cy);
    pc.crop[2] = static_cast<float>(cw);
    pc.crop[3] = static_cast<float>(ch);
    pc.src[0] = static_cast<float>(sw);
    pc.src[1] = static_cast<float>(sh);
    pc.src[2] = flip_y ? 1.0f : 0.0f;
    pc.p[0] = static_cast<float>(mode);
    pc.p[1] = paper;
    pc.p[2] = peak;
    pc.p[3] = pic ? 1.0f : 0.0f;
    for (int i = 0; i < 4; ++i) pc.adj[i] = pic ? pic[i] : (i == 2 ? 0.0f : 1.0f);
    pc.g[0] = sdr_gamma;
    pc.g[1] = gain;
    pc.g[2] = 0.0f;
    pc.g[3] = 0.0f;
    pc.cb[0] = static_cast<float>(colour_blind);   // 0 unless the run asked for it (the picture is active)
    pc.cb[1] = colour_blind_strength;
    pc.cb[2] = colour_blind_pq ? 1.0f : 0.0f;
    pc.cb[3] = flash ? 1.0f : 0.0f;

    VkDescriptorSet set = enc_sets_[next_enc_];
    next_enc_ = (next_enc_ + 1) % kSetRing;
    VkDescriptorImageInfo dii = {nearest ? nearest_ : linear_, src, src_layout};
    VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstSet = set;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    w.pImageInfo = &dii;
    vkUpdateDescriptorSets(dev_->device(), 1, &w, 0, nullptr);

    VkRenderingAttachmentInfo att = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    att.imageView = dst_view;
    att.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    att.loadOp = keep_aspect ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    att.clearValue.color = {{0.0f, 0.0f, 0.0f, 1.0f}};
    VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea = {{0, 0}, dst_extent};
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &att;
    vkCmdBeginRendering(cb, &ri);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, enc_layout_, 0, 1, &set, 0, nullptr);
    const VkViewport vpt = {0, 0, static_cast<float>(dw), static_cast<float>(dh), 0, 1};
    const VkRect2D scissor = {{0, 0}, dst_extent};
    vkCmdSetViewport(cb, 0, 1, &vpt);
    vkCmdSetScissor(cb, 0, 1, &scissor);
    vkCmdPushConstants(cb, enc_layout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pc, &pc);
    vkCmdDraw(cb, 3, 1, 0, 0);
    vkCmdEndRendering(cb);
}

bool OutputPass::flash_limit(VkCommandBuffer cb, VkImageView src, VkExtent2D src_extent, const int32_t crop_in[4], VkImageLayout src_layout, int mode,
                             bool pq, float paper, int level, bool update) {
    if (!flash_pipe_ || !src) return false;
    // a second encode in the same present (frame generation's HUD-less colour, update false) reuses this frame's state: no second update
    if (!update) return flash_last_ns_ != 0;
    const uint64_t now = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    const bool first = !flash_last_ns_;
    const bool reset = first || now - flash_last_ns_ > 500000000ull || src_extent.width != flash_extent_.width ||
                       src_extent.height != flash_extent_.height || mode != flash_mode_ || pq != flash_pq_;
    const double dt = flash_last_ns_ ? static_cast<double>(now - flash_last_ns_) * 1e-9 : 0.0;
    flash_last_ns_ = now;
    flash_extent_ = src_extent;
    flash_mode_ = mode;
    flash_pq_ = pq;

    const int32_t sw = static_cast<int32_t>(src_extent.width), sh = static_cast<int32_t>(src_extent.height);
    FlashPush pc = {};
    pc.crop[0] = 0, pc.crop[1] = 0, pc.crop[2] = static_cast<float>(sw), pc.crop[3] = static_cast<float>(sh);
    if (crop_in && crop_in[2] > 0 && crop_in[3] > 0) {
        const int32_t x0 = std::clamp(crop_in[0], 0, sw - 1), y0 = std::clamp(crop_in[1], 0, sh - 1);
        pc.crop[0] = static_cast<float>(x0);
        pc.crop[1] = static_cast<float>(y0);
        pc.crop[2] = static_cast<float>(std::clamp(crop_in[0] + crop_in[2], x0 + 1, sw) - x0);
        pc.crop[3] = static_cast<float>(std::clamp(crop_in[1] + crop_in[3], y0 + 1, sh) - y0);
    }
    pc.src[0] = static_cast<float>(sw);
    pc.src[1] = static_cast<float>(sh);
    pc.src[2] = static_cast<float>(mode);
    pc.src[3] = pq ? 1.0f : 0.0f;
    pc.p[0] = static_cast<float>(dt);
    pc.p[1] = paper > 0 ? paper : 203.0f;
    pc.p[2] = level >= 2 ? 0.0f : 1.5f;   // strong: always limit; on: from a second flash within about 0.7 s (the count decays by e each second)
    pc.p[3] = first ? 2.0f : reset ? 1.0f : 0.0f;   // a restart keeps a dimmed gain (it comes back slowly, no sudden brightening)

    VkDescriptorSet set = flash_sets_[next_flash_];
    next_flash_ = (next_flash_ + 1) % kSetRing;
    VkDescriptorImageInfo dii = {linear_, src, src_layout};
    VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
    w.dstSet = set;
    w.descriptorCount = 1;
    w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    w.pImageInfo = &dii;
    vkUpdateDescriptorSets(dev_->device(), 1, &w, 0, nullptr);

    // the last frame's encode (and update) read or wrote the state before this update writes it; then this update before this frame's encode
    auto barrier = [&](VkPipelineStageFlags2 src_stage, VkAccessFlags2 src_access, VkPipelineStageFlags2 dst_stage, VkAccessFlags2 dst_access) {
        VkBufferMemoryBarrier2 b = {VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
        b.srcStageMask = src_stage;
        b.srcAccessMask = src_access;
        b.dstStageMask = dst_stage;
        b.dstAccessMask = dst_access;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.buffer = flash_buf_.buffer;
        b.offset = 0;
        b.size = VK_WHOLE_SIZE;
        VkDependencyInfo di = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        di.bufferMemoryBarrierCount = 1;
        di.pBufferMemoryBarriers = &b;
        vkCmdPipelineBarrier2(cb, &di);
    };
    barrier(VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, flash_pipe_);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, flash_layout_, 0, 1, &set, 0, nullptr);
    vkCmdPushConstants(cb, flash_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof pc, &pc);
    vkCmdDispatch(cb, 1, 1, 1);
    barrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
            VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
    if (reset) NXLOG_I(kTag, "flash limiter (%s): started on a %dx%d source, mode %d%s", level >= 2 ? "strong" : "on", sw, sh, mode, pq ? " (PQ)" : "");
    ++flash_frames_;
    return true;
}

int OutputPass::record(VkCommandBuffer cb, VkImageView dst_view, VkFormat dst_format, VkExtent2D dst_extent, const OutputParams& p) {
    if (!dev_ || !dst_extent.width || !dst_extent.height || !p.src_extent.width || !p.src_extent.height) return -1;
    int mode = 0;
    switch (p.out) {
        case OutputKind::Sdr8: mode = p.src_linear ? 1 : 0; break;
        case OutputKind::Hdr10: mode = p.src_pq ? 0 : 2; break;   // a PQ source into an HDR10 swapchain: a plain copy (mode 0)
        case OutputKind::ScRgb: mode = 3; break;
    }

    // the picture controls work on display-referred SDR values, not on PQ code values: off for the game's own PQ picture
    const bool pq_copy = p.src_pq && p.out == OutputKind::Hdr10;
    const float* pic = p.picture && !pq_copy ? p.pic : nullptr;
    // the colour-blind filter works on light, so it also runs on the game's own PQ picture (decoded in the shader, cb.z)
    const int colour_blind = p.picture ? p.colour_blind : 0;
    const bool flash = p.picture && p.flash_reduce > 0 &&
                       flash_limit(cb, p.src, p.src_extent, p.crop, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, mode, pq_copy, p.paper_white_nits, p.flash_reduce,
                                   p.flash_update);

    // FSR 1: only when the picture on screen is larger than the source crop and the crop starts at the origin
    const int32_t sw = static_cast<int32_t>(p.src_extent.width), sh = static_cast<int32_t>(p.src_extent.height);
    const bool has_crop = p.crop[2] > 0 && p.crop[3] > 0;
    const double cw = has_crop ? std::min(p.crop[2], sw) : sw, ch = has_crop ? std::min(p.crop[3], sh) : sh;
    double pw = dst_extent.width, ph = dst_extent.height;
    if (p.keep_aspect) {
        const double a = cw / ch, b = static_cast<double>(dst_extent.width) / dst_extent.height;
        if (a > b) ph = pw / a;
        else pw = ph * a;
    }
    const uint32_t upw = std::max(1u, static_cast<uint32_t>(std::lround(pw))), uph = std::max(1u, static_cast<uint32_t>(std::lround(ph)));
    const bool origin_ok = !has_crop || (p.crop[0] == 0 && p.crop[1] == 0);
    if ((p.fsr1 || p.nis) && origin_ok && (upw > cw + 0.5 || uph > ch + 0.5)) {
        const VkExtent2D in_view = {static_cast<uint32_t>(cw), static_cast<uint32_t>(ch)};
        const VkExtent2D out = {upw, uph};
        if (p.nis && !nis_tried_) {
            nis_tried_ = true;
            if (!nis_.init(*dev_)) NXLOG_W(kTag, "NVIDIA Image Scaling is not available (its pipeline failed): FSR 1 is used instead");
        }
        SpatialUpscaler* su = p.nis && nis_.initialised() && nis_.supports(in_view, out) ? static_cast<SpatialUpscaler*>(&nis_)
                              : fsr_.initialised()                                   ? static_cast<SpatialUpscaler*>(&fsr_)
                                                                                     : nullptr;
        // display-referred picture: the HDR window texture is 1.0 = paper white, so no pre-scale; SDR bytes are already [0,1]
        if (VkImageView up = su ? su->upscale(cb, p.src, in_view, p.src_extent, out, p.src_linear, 1.0f, p.sharpness) : VK_NULL_HANDLE) {
            const int32_t whole[4] = {0, 0, 0, 0};
            encode(cb, dst_view, dst_format, dst_extent, up, VkExtent2D{upw, uph}, whole, p.keep_aspect, p.flip_y, mode, p.paper_white_nits, p.peak_nits, VK_IMAGE_LAYOUT_GENERAL, pic, p.sdr_gamma, p.scene_gain, colour_blind, pq_copy,
                   p.colour_blind_strength, flash);
            return mode;
        }
    }
    encode(cb, dst_view, dst_format, dst_extent, p.src, p.src_extent, p.crop, p.keep_aspect, p.flip_y, mode, p.paper_white_nits, p.peak_nits, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, pic, p.sdr_gamma, p.scene_gain, colour_blind, pq_copy,
                   p.colour_blind_strength, flash);
    return mode;
}

}  // namespace nxrt::extras
