// SPDX-License-Identifier: GPL-3.0-or-later
// Light of the sky that comes over the edges of far things (own::SkyRim in nxrt/own_effects.h): the smooth sky where nothing solid is, softened in
// four sizes. In caves the finished picture's light instead, where it comes in from outside (SkyRim::of_picture). The last step (own_final.cpp) lays them over what is far away. The scene itself is not blurred.
#pragma once
#include <vector>

#include "own_part.h"

namespace nxrt::own {

class RimPictures {
public:
    static constexpr uint32_t kLevels = 4;    // a quarter of the size, and half of the one before, of a picture that has no more than 720 lines
    bool init(const Shared& shared, VkDescriptorSetLayout sky_layout);   // the layout of set 3 of the sky's shaders
    void shutdown(const Shared& shared);
    void try_again() { std::erase_if(mark_pipelines_, [](const MarkPipeline& p) { return !p.pipeline; }); }   // Part::try_again
    void ahead(const Shared& shared);     // Part::ahead
    // After the scene's pass. depth is the scene's, in SHADER_READ_ONLY_OPTIMAL; sky holds this frame's sky. Sets c.rim, or leaves it as it is on failure.
    // The sky gets c.contrast. With SkyRim::of_picture it needs no sky, but c.lit, c.fog_buffer and c.any_cube, and with marks sets c.rim_marks too.
    void record(Context& c, const Shared& shared, VkDescriptorSet sky, VkImageView depth, bool fogged = false);   // fogged: c.lit has its fog
    void rest(const Context& c, const Shared& shared);   // in every frame: gives the memory back when they were not needed for a while

private:
    bool sizes(const Context& c, const Shared& shared, bool marked);
    void marks(Context& c, const Shared& shared, bool fogged, bool mask);   // Scene::openings. mask: into mask_
    VkPipeline mark_pipeline(const Shared& shared, VkFormat position, bool strip, bool mask);
    void drop_images(const Context& c, const Shared& shared);
    VkDescriptorSetLayout set_layout_ = VK_NULL_HANDLE, contrast_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkPipeline sky_ = VK_NULL_HANDLE, pressed_ = VK_NULL_HANDLE, less_ = VK_NULL_HANDLE, blur_ = VK_NULL_HANDLE;   // pressed_: the sky with local contrast
    // For the light of the finished picture.
    struct MarkPipeline { VkFormat position; bool strip, mask; VkPipeline pipeline; };
    VkDescriptorSetLayout picture_set_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout picture_layout_ = VK_NULL_HANDLE;
    VkPipeline open_ = VK_NULL_HANDLE;
    VkShaderModule mark_vs_ = VK_NULL_HANDLE, mark_fs_ = VK_NULL_HANDLE, mask_fs_ = VK_NULL_HANDLE;
    std::vector<MarkPipeline> mark_pipelines_;     // a failure is kept too
    SlotSets picture_sets_, contrast_sets_;
    VkSampler sampler_ = VK_NULL_HANDLE;
    SlotSets sets_;                            // for each slot: the depth, what each blur reads, and half_
    gfx::Image half_, few_, across_[kLevels], done_[kLevels];
    gfx::Image mask_;                          // c.rim_marks, only once there were marks
    VkExtent2D made_ = {};                     // the picture's size they are for
    bool as_drawn_ = false;                    // and Effects::glow_as_drawn
    NotMade none_;
    uint64_t used_ = 0;
};

}  // namespace nxrt::own
