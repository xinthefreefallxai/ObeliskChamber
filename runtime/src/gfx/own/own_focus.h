// SPDX-License-Identifier: GPL-3.0-or-later
// Our own renderer's focus blur: what lies behind the distance the game's camera is focused on gets soft, in some cutscenes also what lies
// before it. A step on the smoothed picture while it is still linear, before the bloom and the tone curve (own_final.h), as in the game. What it
// does and how strongly is the game's own setting of each frame (own::Lens, nxrt/own_effects.h); nothing runs while that says all is sharp.
//
// The softness of each point of the scene follows from its depth, steadied over the frames because the depth moves with the smoothing's jitter.
// A half-size copy of the picture holds it as its fourth channel. The copy is blurred with points on two rings and mixed into the picture.
// All of that is only done in squares of 16 pixels that have something soft in them or next to them: elsewhere it would write what is there already.
#pragma once
#include "own_part.h"

namespace nxrt::own {

class Focus {
public:
    bool init(const Shared& shared);
    void shutdown();
    static bool wanted(const FrameScene& scene);
    // picture is the linear one at c.extent, depth the ground's (Context::ground_depth) and motion the target made with it (own_motion.h), both at scene's size, all in
    // SHADER_READ_ONLY_OPTIMAL. motion null: nothing is steadied. on: this picture goes on from the last one. shake: where the scene and its depth
    // are moved and the picture is not, as a share of the picture, rows down. Returns the picture with its
    // focus in the same layout, or the one it got when there is nothing to do or it cannot be done.
    VkImageView record(Context& c, VkImageView picture, VkImageView depth, VkExtent2D scene, VkImageView motion, bool on, const float (&shake)[2] = {});
    void idle(uint64_t frame);            // a frame without it: the images are freed when that goes on

    // For the tests.
    bool dense = false;                   // work on every square and steady every point, whether something is soft there or not. It must look the same
    const gfx::Buffer& list() const { return list_; }   // the last frame's squares: their number is the fourth

private:
    enum Pipe : uint32_t { kSoften, kTiles, kHalf, kBlur, kPipes };
    bool images(const Context& c, VkExtent2D scene, bool wide);
    void drop_images(uint64_t frame);
    void smaller(VkCommandBuffer cb);     // fills small_ from half_

    const Shared* shared_ = nullptr;
    VkDescriptorSetLayout layouts_[kPipes] = {}, show_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout pipe_layouts_[kPipes] = {}, show_pipe_layout_ = VK_NULL_HANDLE;
    VkPipeline pipes_[kPipes] = {}, show_ = VK_NULL_HANDLE;
    VkSampler linear_ = VK_NULL_HANDLE, nearest_ = VK_NULL_HANDLE;
    SlotSets sets_[kPipes], show_sets_;
    gfx::Buffer no_exposure_;
    gfx::Buffer marks_, list_;            // which groups of soft_ and which squares have something soft; those squares, after the numbers of an indirect dispatch
    gfx::Image half_, small_, soft_[2], blurred_;   // soft_: the softness at the scene's size, this frame's and the last one's
    uint32_t next_ = 0;                   // the one of soft_ that is written next
    uint64_t ran_at_ = 0;                 // the frame, 0: soft_ holds nothing
    uint64_t told_ = 0;
    VkExtent2D failed_ = {};              // the size for which the images could not be made, and the frame
    uint64_t failed_at_ = 0;
};

}  // namespace nxrt::own
