// SPDX-License-Identifier: GPL-3.0-or-later
// Our scene as a target for what the game draws into its own: markers, cursors, health bars. The game draws those after it put the exposure on its scene
// and they are not exposed themselves, while ours is exposed at the very end. So they are drawn on a copy that is exposed, in the format of the game's
// scene (marks_format), and what they changed goes back without the exposure.
#pragma once
#include <initializer_list>

#include "own_renderer.h"
#include "own_vk.h"

namespace nxrt::own {

class Marks {
public:
    bool init(gfx::Device& dev, uint32_t slots);
    void shutdown();                         // the device is idle
    void use(uint32_t slot, const Between& scene);   // once for a scene, before the first on. The slot's earlier commands have finished
    // The game's picture of where people are gets ours, which scene.people must have. Outside a render pass, before the first on. to: all of it, in
    // COLOR_ATTACHMENT_OPTIMAL before and after. What reads it has to wait for a colour attachment.
    static constexpr VkFormat kPeople = VK_FORMAT_R8G8B8A8_UNORM;
    void people(VkCommandBuffer cb, uint32_t slot, const Between& scene, VkImageView to, VkExtent2D extent);
    // Both outside a render pass, between Renderer::scene and Renderer::finish, in turns, with a scene that has the two pictures for marks. After on,
    // scene.marks is there to draw on and it, motion, numbers and depth are attachments (COLOR_ATTACHMENT_ and DEPTH_STENCIL_ATTACHMENT_OPTIMAL). off puts
    // what was drawn into scene.color, and all are again what Between says. slot as for Renderer::scene.
    void on(VkCommandBuffer cb, uint32_t slot, const Between& scene);
    void off(VkCommandBuffer cb, uint32_t slot, const Between& scene);

private:
    void draw(VkCommandBuffer cb, uint32_t slot, const Between& scene, VkPipeline pipe, std::initializer_list<const gfx::Image*> to, VkAttachmentLoadOp load);

    gfx::Device* dev_ = nullptr;
    VkDescriptorSetLayout set_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkPipeline on_ = VK_NULL_HANDLE, off_ = VK_NULL_HANDLE, people_ = VK_NULL_HANDLE;
    VkSampler nearest_ = VK_NULL_HANDLE;
    SlotSets sets_;
    gfx::Buffer known_;                      // stands in where the exposure is not in a buffer
};

}  // namespace nxrt::own
