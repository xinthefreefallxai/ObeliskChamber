// SPDX-License-Identifier: GPL-3.0-or-later
// Static patches of darkness that lie on the ground, in a picture of losses of the scene's full size.
#pragma once
#include "own_part.h"

namespace nxrt::own {
class Spots {
public:
    bool init(const Shared& shared, VkFormat target);
    bool prepare(Context& c);
    bool draw(const Context& c, VkExtent2D size, VkImageView depth, VkSampler nearest,
              const float* dx, const float* dy, const float* origin);
    void shutdown();

private:
    const Shared* shared_ = nullptr;
    VkDescriptorSetLayout inputs_ = VK_NULL_HANDLE;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkPipeline pipeline_ = VK_NULL_HANDLE;
    SlotSets sets_;
    gfx::Buffer rows_[kSlots];
    uint32_t count_ = 0, misses_ = 0;
};
}  // namespace nxrt::own
