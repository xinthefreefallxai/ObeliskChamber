// SPDX-License-Identifier: GPL-3.0-or-later
// Small Vulkan helpers for our own renderer's parts. Every object made here is counted by the leak gauges (vk_gauges.h), so destroy it with
// the function next to the one that made it.
#pragma once

#include <atomic>
#include <volk.h>

#include <cstdint>
#include <utility>
#include <vector>

#include "nxrt/gfx.h"

namespace nxrt::own {

// What the barriers have to know of the graphics card. Before the first one.
void barriers_for(const gfx::Device& dev);
// After the barrier with which a picture that was read is drawn on again. Nothing has written since the read, so that barrier names no write. That is
// enough by the rules, but Intel's driver then loses what is drawn or cleared next (seen on a UHD Graphics with 31.0.101.2145). There everything waits
// for everything here; other cards get nothing. image_barrier does it by itself, a barrier made by hand has to call it.
void drawn_on_again(VkCommandBuffer cb);
void image_barrier(VkCommandBuffer cb, VkImage image, VkImageAspectFlags aspect, VkImageLayout from, VkImageLayout to, VkPipelineStageFlags2 src_stage,
                   VkAccessFlags2 src_access, VkPipelineStageFlags2 dst_stage, VkAccessFlags2 dst_access, uint32_t layers = 1);

VkShaderModule make_module(VkDevice d, const uint32_t* code, size_t bytes);   // null on failure
VkDescriptorSetLayout make_set_layout(VkDevice d, const std::vector<VkDescriptorSetLayoutBinding>& bindings, const void* next = nullptr,
                                      VkDescriptorSetLayoutCreateFlags flags = 0, VkResult* why = nullptr, bool* supported = nullptr);   // supported: ask before creation
// The most samplers, textures (one with its sampler counts as both), storage buffers and so on that a pipeline layout of ours has for one stage, and the most sets
// it has. Of a set with the larger limits of those written after binding only the buffers count. The graphics card allows few of them (own_card.h, own_textures.h), and the test's own has no such limit.
struct StageUse { uint32_t samplers = 0, textures = 0, buffers = 0, images = 0, uniforms = 0, sets = 0; };
StageUse most_in_a_stage();               // since the last forget_most
void forget_most();
extern void (*module_for_test)(const uint32_t* code, size_t bytes);   // null outside tests: every shader that is made, on any thread
VkPipelineLayout make_pipeline_layout(VkDevice d, const std::vector<VkDescriptorSetLayout>& sets, const VkPushConstantRange* push = nullptr);
VkSampler make_sampler(VkDevice d, const VkSamplerCreateInfo& info);
bool make_view(VkDevice d, const VkImageViewCreateInfo& info, VkImageView* view);
void drop(VkDevice d, VkShaderModule& m);
void drop(VkDevice d, VkDescriptorSetLayout& l);
void drop(VkDevice d, VkPipelineLayout& l);
void drop(VkDevice d, VkPipeline& p);
void drop(VkDevice d, VkSampler& s);

// A shader that only this block needs. It goes at the end of the block, also when something throws before that: else it would outlive the device.
class LocalModule {
public:
    LocalModule(VkDevice d, const uint32_t* code, size_t bytes) : d_(d), m_(make_module(d, code, bytes)) {}
    ~LocalModule() { drop(d_, m_); }
    LocalModule(const LocalModule&) = delete;
    LocalModule& operator=(const LocalModule&) = delete;
    operator VkShaderModule() const { return m_; }   // null: it could not be made

private:
    VkDevice d_;
    VkShaderModule m_;
};

// Which faces the pipelines with dynamic_faces draw. It says so again only when it changes, so begin with a new one after any other pipeline.
class Faces {
public:
    // clockwise: front faces are, as seen on the target, whose first row is its top
    void set(VkCommandBuffer cb, VkCullModeFlags cull, bool clockwise) {
        const VkFrontFace front = clockwise ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE;
        if (cull != cull_) vkCmdSetCullMode(cb, cull_ = cull);
        if (front != front_) vkCmdSetFrontFace(cb, front_ = front);
    }

private:
    VkCullModeFlags cull_ = VK_CULL_MODE_FLAG_BITS_MAX_ENUM;
    VkFrontFace front_ = VK_FRONT_FACE_MAX_ENUM;
};

// A descriptor pool with one set of the same layout for each frame in flight.
class SlotSets {
public:
    bool init(VkDevice d, VkDescriptorSetLayout layout, const std::vector<VkDescriptorPoolSize>& per_set, uint32_t count,
              VkDescriptorPoolCreateFlags flags = 0, VkResult* why = nullptr);
    void shutdown(VkDevice d);
    VkDescriptorSet operator[](uint32_t slot) const { return sets_[slot % sets_.size()]; }

private:
    VkDescriptorPool pool_ = VK_NULL_HANDLE;
    std::vector<VkDescriptorSet> sets_;
};

// Viewport and scissor are always dynamic. Depth is reversed: 1 at the camera, 0 far away.
struct PipelineDesc {
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;   // fs null: depth only
    VkPipelineVertexInputStateCreateInfo vertex = {VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    const char* name = "a part";          // what it is for, in the log. A text that stays
    bool dynamic_faces = false;           // vkCmdSetFrontFace and vkCmdSetCullMode
    bool dynamic_depth = false;           // vkCmdSetDepthTestEnable, vkCmdSetDepthWriteEnable and vkCmdSetDepthCompareOp
    bool dynamic_stride = false;          // the strides come from vkCmdBindVertexBuffers2
    bool dynamic_rate = false;            // vkCmdSetFragmentShadingRateKHR, requires Device::features().fragment_shading_rate
    bool robust_vertices = false;         // reads beyond the bound size give zero or something else of the same buffer, no crash. Needs Device::features().ubo_robustness
    VkPrimitiveTopology topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkCullModeFlags cull = VK_CULL_MODE_NONE;
    VkFrontFace front = VK_FRONT_FACE_COUNTER_CLOCKWISE;                 // as seen on the target, whose first row is its top
    VkFormat color = VK_FORMAT_UNDEFINED, depth = VK_FORMAT_UNDEFINED;   // undefined: not attached
    bool depth_test = false, depth_write = false, depth_clamp = false;
    VkCompareOp compare = VK_COMPARE_OP_GREATER;
    const VkPipelineColorBlendAttachmentState* blend = nullptr;          // null: no blending, all channels written
    bool twice = false;                   // a second picture of the format `color` is attached. Not with surfaces
    bool surfaces = false;                // solid scene, with normal/material and light shares
    bool over_surfaces = false;           // with these: of the first of the two only alpha, the larger of the two. Needs Device::features().independent_blend
    bool projected = false;               // fragment specialization 0: marks on the solid scene, fog laid over the scene, light that runs (shaders/running.glsl)
    bool one_layer = false;               // fragment specialization 1, for the world's materials with one layer and nothing else (shaders/world_surface.glsl)
    bool common = false;                  // the same one, for the world's materials without the looks that few have. Not with one_layer
    bool lamp_shadows = false;            // fragment specialization 2: people's shadows in the light of single lamps (shaders/lamp_shadow.glsl)
    bool plain = false;                   // fragment specialization 3: the last step without the looks of few scenes (shaders/final.frag), effects that tell how they move
    uint32_t figure = 0;                  // fragment specialization 4: of people only the bodies (1) or only the lines round them (2), or only bodies of one kind without the looks that few have (2 more than the kind) (shaders/characters.glsl)
    bool no_color = false;                // it writes none of the pictures, only the depth
};
VkPipeline make_pipeline(VkDevice d, const PipelineDesc& desc);          // null on failure
// While drawing: by another thread, as `order` does (own_orders.h). What desc points to may go at once, its shaders and its layout stay until end_orders.
VkPipeline make_pipeline(VkDevice d, const PipelineDesc& desc, bool& later);

extern int retired_throws_for_test;   // the so-manieth time from now on that Retired needs room there is no memory for it
// Images and buffers that a frame in flight may still use. They are freed once every slot has been started again.
class Retired {
public:
    // Takes it: the caller's is empty then. If there is no memory for the list this throws, and it is still the caller's: never of both, never of neither.
    void push(gfx::Image& i, uint64_t frame) {
        if (!i) return;
        room();
        items_.push_back({std::exchange(i, {}), {}, frame});
    }
    void push(gfx::Buffer& b, uint64_t frame) {
        if (!b) return;
        room();
        items_.push_back({{}, std::exchange(b, {}), frame});
    }
    void room();                          // the next push throws nothing. For who makes something first that is to be given up at once
    void collect(gfx::Device& dev, uint64_t frame, uint32_t slots);
    void all(gfx::Device& dev);           // all users are finished
    bool empty() const { return items_.empty(); }
    uint64_t returned() const { return returned_; }   // images freed

private:
    struct Item {
        gfx::Image image;
        gfx::Buffer buffer;
        uint64_t at = 0;
    };
    std::vector<Item> items_;
    uint64_t returned_ = 0;
};

}  // namespace nxrt::own
