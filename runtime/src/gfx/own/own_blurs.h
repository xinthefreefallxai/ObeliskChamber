// SPDX-License-Identifier: GPL-3.0-or-later
// Our own renderer's blurs that come from movement, not from the camera's lens (that is own_focus.h). Each is one pass over the picture while it
// is still linear. What it does and how strongly is the game's own setting of each frame (nxrt/own_effects.h); nothing runs while that is 0.
#pragma once
#include "own_part.h"

namespace nxrt::own {

class Blurs {
public:
    bool init(const Shared& shared);
    void shutdown();
    // The camera's shutter (own::Shutter): what moves fast is smeared a little towards where it came from. Before the smoothing, on the scene at the size
    // it was drawn at. depth is the scene's, motion its motion target (own_motion.h), all in SHADER_READ_ONLY_OPTIMAL and good for a picture that goes
    // on from the last one. Returns the smeared picture in the same layout, or the one it got when there is nothing to do or it cannot be done. Both can be drawn on.
    const gfx::Image* moving(Context& c, const gfx::Image* picture, VkImageView depth, VkImageView motion);
    // The look while time is turned back (own::TimeBack), after the shutter and before the smoothing, with Context::surface_image for the people.
    // Without that everything counts as the world. Returns as moving does.
    const gfx::Image* time_back(Context& c, const gfx::Image* picture);
    // The same for the picture of the late effects (own_overlay.h), which is laid over one that has it already. Everything in it counts as the world.
    const gfx::Image* time_back_late(Context& c, const gfx::Image* picture, VkImageView scene);
    // The soft glow over people alone (Effects::people_glow), on the scene as it was drawn, before its fog, with Context::surface_image. Without that there
    // is none. scene is in SHADER_READ_ONLY_OPTIMAL before and after, and can be drawn on.
    void people_glow(Context& c, const gfx::Image& scene);
    static bool glows(const FrameScene& scene);    // people_glow has something to do and needs the people
    static bool trails(const FrameScene& scene);   // the shutter is open: moving has something to do and needs the motion target
    static bool needs_people(const FrameScene& scene);
    // Whether one of the steps after the shutter has something to do on a finished picture of this size. They need the fog on the picture.
    static bool wanted(const FrameScene& scene, VkExtent2D out);
    // The pull of a blow or a zoom (own::Streaks), on the finished size and after the focus blur. Returns as moving does.
    VkImageView streaks(Context& c, VkImageView picture);
    // The soft picture behind a menu (own::Soften), after the streaks. Returns as moving does.
    VkImageView soften(Context& c, VkImageView picture);

private:
    static constexpr uint32_t kImages = 3, kPushSize = 80;
    struct Step {
        VkPipeline pipe = VK_NULL_HANDLE;
        SlotSets sets;
    };
    bool make(Step& s, const uint32_t* code, size_t size, VkShaderModule vs, bool add = false);   // add: onto what is there
    // Into one of Shared::targets. The first image is the picture. Null: there was none.
    const gfx::Image* draw(Context& c, Step& s, std::initializer_list<VkImageView> images, const void* push, VkImageView also = VK_NULL_HANDLE);   // also: not to draw on
    // Onto the part of `to` that `area` says. over: what it holds stays below. Else it is lost.
    void pass(const Context& c, Step& s, const gfx::Image& to, VkExtent2D area, bool over, std::initializer_list<VkImageView> images, const void* push);
    const gfx::Image* turn(Context& c, Step& s, const gfx::Image* picture, uint32_t people, VkImageView also = VK_NULL_HANDLE);   // as BackPush has them
    void bind_exposure(Context& c, Step& s, bool measured);

    const Shared* shared_ = nullptr;
    VkDescriptorSetLayout layout_ = VK_NULL_HANDLE;
    VkPipelineLayout pipe_layout_ = VK_NULL_HANDLE;
    VkSampler linear_ = VK_NULL_HANDLE, nearest_ = VK_NULL_HANDLE;   // for the first image, and for the others
    Step moving_, back_, back_late_, streaks_, across_, down_, people_[4];
    gfx::Image half_[2];                  // the glow over people, at half the scene's size. Given back when there was none for a while
    uint64_t half_used_ = 0, half_failed_ = 0;   // the last frame with one, and that in which there was no memory for it
    gfx::Buffer no_exposure_;             // bound where the exposure is not a measured one
    uint64_t told_ = 0;
    bool turned_ = false;                 // the last picture was one of time turned back
    bool pulled_ = false, softened_ = false;   // the last picture had streaks, was soft
};

}  // namespace nxrt::own
