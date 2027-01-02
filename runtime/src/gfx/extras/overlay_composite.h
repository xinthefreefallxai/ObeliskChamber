// SPDX-License-Identifier: GPL-3.0-or-later
// HDR overlay composite (overlay.cpp draws ImGui here when the swapchain is HDR).
//   ImGui renders into a transparent RGBA8 UNORM target. Composite its premultiplied texels in linear light, with UI white at
//   paper white. scRGB supports hardware blending. For HDR10, read the PQ background under the UI before encoding the result.
#pragma once
#include <volk.h>

#include <cstdint>
#include <map>
#include <vector>

#include "nxrt/extras.h"
#include "nxrt/gfx.h"

namespace nxrt::extras {

class OverlayComposite {
public:
    OverlayComposite() = default;
    ~OverlayComposite() { shutdown(); }
    OverlayComposite(const OverlayComposite&) = delete;
    OverlayComposite& operator=(const OverlayComposite&) = delete;

    bool init(gfx::Device& dev);
    void shutdown();
    bool initialised() const { return dev_ != nullptr; }

    // Creates (or, when the size changed, recreates) the RGBA8 target. Waits for the device when it has to free the old one.
    bool ensure_target(VkExtent2D extent);
    VkImage target_image() const { return target_.image; }
    VkImageView target_view() const { return target_.view; }

    // Records the transition of the target to COLOR_ATTACHMENT_OPTIMAL. The caller then renders the ImGui overlay into target_view().
    void begin_overlay(VkCommandBuffer cb);
    // Non-overlapping regions in framebuffer pixels. Leave the frame in COLOR_ATTACHMENT_OPTIMAL.
    void composite(const gfx::FrameInfo& frame, const std::vector<VkRect2D>& regions, OutputKind kind, float paper_white_nits, float peak_nits);

    static constexpr uint32_t kSetRing = 8;

private:
    VkPipeline pipeline(VkFormat fmt);
    bool copy_background(const gfx::FrameInfo& frame, const std::vector<VkRect2D>& regions);

    gfx::Device* dev_ = nullptr;
    VkSampler linear_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout set_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkShaderModule vs_ = VK_NULL_HANDLE, fs_ = VK_NULL_HANDLE;
    VkDescriptorPool pool_ = VK_NULL_HANDLE;
    VkDescriptorSet sets_[kSetRing] = {};
    uint32_t next_set_ = 0;
    std::map<VkFormat, VkPipeline> pipes_;

    gfx::Image target_;
    gfx::Image background_;
    VkFormat background_format_ = VK_FORMAT_UNDEFINED;
    VkExtent2D extent_ = {};
    bool target_read_ = false;            // the target is in SHADER_READ_ONLY_OPTIMAL (after composite), else UNDEFINED / COLOR_ATTACHMENT
};

}  // namespace nxrt::extras
