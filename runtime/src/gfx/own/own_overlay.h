// SPDX-License-Identifier: GPL-3.0-or-later
// Our own renderer's picture for the few effects that come after the focus blur and the upscaler: marks over people's heads, sparks and smoke of close
// shots. They stay clear whatever the camera's lens is set to. As in the game they are drawn smaller than the finished picture, with a depth of their
// own, and laid over it. Nothing is made or drawn in a frame without one.
#pragma once
#include "own_part.h"

namespace nxrt::own {

class Overlay {
public:
    bool init(const Shared& shared);
    void shutdown();
    void idle(uint64_t frame);            // a frame without it: its images are freed when that lasts
    // Begins a pass on the small picture. f: of the finished picture's size. shake: how far the scene, in parts of its size and rows down, is moved in this
    // frame while the finished picture is not. depth: Context::ground_depth, which hides them. seen: Context::scene_depth, with
    // the water, before which they fade. Both in SHADER_READ_ONLY_OPTIMAL. to: what the parts draw with. False: there is no memory for it.
    bool begin(const Context& f, VkImageView depth, VkImageView seen, const float (&shake)[2], Context& to);
    // Ends that pass. What it drew, in SHADER_READ_ONLY_OPTIMAL: its colour is light, its alpha the part of what is behind that stays.
    const gfx::Image* end(const Context& f);
    // Lays that, or what a step made of it at the same size, over the picture, which is linear light. Returns the new picture, in SHADER_READ_ONLY_OPTIMAL
    // as the one it got.
    VkImageView lay(const Context& f, const gfx::Image& late, VkImageView picture);

private:
    bool image(gfx::Image& i, VkExtent2D size, VkFormat format, VkImageUsageFlags usage, const char* name, uint64_t frame);
    void full_screen(VkCommandBuffer cb, VkPipeline pipe, VkDescriptorSet set, VkImageView first, VkImageView second, const float (&push)[8]);

    const Shared* shared_ = nullptr;
    VkDescriptorSetLayout set_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkSampler sampler_ = VK_NULL_HANDLE;
    VkPipeline depth_pipe_ = VK_NULL_HANDLE, lay_pipe_ = VK_NULL_HANDLE;
    SlotSets sets_;                       // two for each slot
    gfx::Image small_, small_depth_, out_;
    VkExtent2D part_ = {};                // of the small picture that shows something
    uint64_t used_ = 0;
    NotMade none_;
};

}  // namespace nxrt::own
