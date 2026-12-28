// SPDX-License-Identifier: GPL-3.0-or-later
// The water layer supplies coverage and normals. Only its reflection has history, independent of edge smoothing.
#pragma once
#include "own_part.h"

namespace nxrt::own {
class WaterHistory {
public:
    bool init(const Shared& shared);
    bool pipelines(const Shared& shared, VkPipelineLayout layout);
    bool prepare(const Shared& shared, Context& c, const WaterReflection& settings);
    void try_again() { refused_ = false; }
    void shutdown(gfx::Device& dev);
    void discard() { last_ = 0; ready_ = false; }
    void shortage(const Shared& shared, const Context& c);
    void skip(const Shared& shared, const Context& c);
    // Begins dynamic rendering on success. Takes its size from the visible part of this view.
    bool begin(const Shared& shared, Context& c, const WaterReflection& settings);
    void finish(const Shared& shared, const Context& c);
    void capture(const Context& c, VkPipelineLayout layout, VkDescriptorSet set);
    VkImageView source(const Context& c) const { return ready_ ? forward_.view : c.behind_color; }
    VkImageView prior_depth(const Context& c) const { return ready_ ? solid_.view : c.behind_depth; }
    VkSampler sampler() const { return sampler_; }
    VkImageView view() const { return history_.view; }
    VkDescriptorBufferInfo data(const Context& c) const { return {settings_[c.slot].buffer, 0, sizeof(Parameters)}; }
    uint32_t levels() const { return history_.mip_levels; }
private:
    struct Parameters {
        float middle[4], right[4], up[4], size[4], shape[4], history[4], shift[4];
        uint32_t steps[4], search[4];
    };
    gfx::Buffer settings_[kSlots];
    VkSampler sampler_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout reduce_set_ = VK_NULL_HANDLE;
    VkPipelineLayout reduce_layout_ = VK_NULL_HANDLE;
    VkShaderModule vertex_ = VK_NULL_HANDLE, reduce_shader_ = VK_NULL_HANDLE, keep_shader_ = VK_NULL_HANDLE;
    bool refused_ = false;
    VkPipeline reduce_ = VK_NULL_HANDLE, capture_ = VK_NULL_HANDLE;
    SlotSets sets_;
    gfx::Image target_, history_, depth_, forward_, solid_;
    struct Views {
        VkImageView mip[5] = {};
        uint64_t used = 0;
        void drop(VkDevice dev);
    } views_;
    std::vector<Views> retired_;
    void retire(const Shared& shared, uint64_t frame);
    uint64_t last_ = 0, used_ = 0;
    uint64_t view_ = 0;
    uint32_t resolution_ = 0;
    float jitter_[2] = {};
    bool ready_ = false;
    VkExtent2D failed_ = {};             // the size that there was no memory for, not asked for again before this frame
    uint64_t retry_ = 0;
    bool images(const Shared& shared, const Context& c, VkExtent2D size);
};
}  // namespace nxrt::own
