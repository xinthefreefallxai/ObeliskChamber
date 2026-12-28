// SPDX-License-Identifier: GPL-3.0-or-later
// Shadows of people in the light of single lamps (shaders/lamp_shadow.glsl). The game picks at most eight lamps for a view and keeps a list of who stands
// near each. A lamp with nobody near, or whose space is not in the view, costs nothing: no map, no draw, and the scenery keeps its ordinary shaders. With somebody near it only the scenery that
// the lamp and such a shadow can reach reads the maps. They are drawn anew in every frame, as people move.
#pragma once
#include <vector>

#include "own_lamp_sides.h"
#include "own_part.h"

namespace nxrt::own {

class LampShadows {
public:
    bool init(const Shared& shared);
    void shutdown();
    void discard() { ready_ = false; }   // the last recorded commands did not reach the queue
    // After every part's prepare. order: which of the view's lights each lamp in the shaders' list is.
    void prepare(Context& c, const Light& light, const uint16_t* order, uint32_t count);
    // What the light's set gets this frame, always valid. The maps only where they are read: held_ has them for as long as that slot's commands run.
    VkDescriptorImageInfo maps() const { return {sampler_, active_ ? maps_->image.view : nothing_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}; }
    VkDescriptorBufferInfo lamps(const Context& c) const { return {active_ ? slots_[c.slot].buffer : zero_.buffer, 0, kBytes}; }
    VkDescriptorBufferInfo no_marks() const { return {zero_.buffer, 0, kBytes}; }

private:
    static constexpr VkDeviceSize kBytes = 560;
    struct Maps {
        gfx::Device& dev;
        gfx::Image image;
        std::vector<VkImageView> layers;
        explicit Maps(gfx::Device& d) : dev(d) {}
        bool create(uint32_t count);
        ~Maps();
    };
    const Shared* shared_ = nullptr;
    std::shared_ptr<Maps> maps_, held_[kSlots];
    gfx::Image nothing_;
    gfx::Buffer zero_, slots_[kSlots];
    VkSampler sampler_ = VK_NULL_HANDLE;
    LampReach reach_;
    bool ready_ = false, active_ = false;
    bool told_ = false;                    // that a picked lamp is not among those read
    bool short_ = false;                   // the last larger set of maps was refused
    uint64_t retry_at_ = 0, used_ = 0;
    uint32_t views_ = 0, lamps_ = 0, sides_ = 0, draws_ = 0, everywhere_ = 0;    // since the last report
};

}  // namespace nxrt::own
