// SPDX-License-Identifier: GPL-3.0-or-later
// Our own renderer's smooth edges and upscaling, between the linear scene and the last step (own_final.h). The scene is drawn at its own size,
// moved by a part of a pixel that is another one each frame, and an upscaler puts the frames together at the picture's size. It is the
// upscaler that the game's DLSS calls get ([dlss] upscaler): DLSS, FSR 3 or XeSS (extras/temporal.h), else the built-in one (extras/taau.h).
//
// It needs to know where each pixel was in the last frame. One pass writes that from the depth and the two cameras, then what moved by itself
// is drawn over it (Part::draw_motion, own_motion.h). Renderer keeps the last camera and says when a picture does not go on from the last.
#pragma once
#include <chrono>
#include <optional>

#include "extras/temporal.h"
#include "nxrt/render_status.h"
#include "own_part.h"

namespace nxrt::own {

inline constexpr VkFormat kMotionFormat = VK_FORMAT_R16G16_SFLOAT;   // shaders/motion_out.glsl

// What the user chose, and what the caller knows of the last picture.
struct Smoothing {
    render_status::Backend upscaler = render_status::Backend::Unknown;   // Unknown: none, the scene is drawn at the picture's size. Auto is not one
    VkExtent2D render = {};               // the size to draw at. Nothing, or more than the picture's: the picture's
    float history_weight = 12.0f;         // the built-in one's (TaauFrame::max_weight)
    float sharpness = 0.0f;               // the others'
    bool guides = false;                  // Guides are wanted
    bool pause = false;                   // the last picture is too long ago to go on from
    float peak = 0.0f;                    // the brightest exposed colour that is shown (Final::brightest). Nothing: white
    extras::TemporalBackend* stand_in = nullptr;   // a test's, in the place of DLSS, FSR 3 or XeSS
};

// The scene's depth (R32F) and motion (kMotionFormat) for frame generation, in GENERAL layout, at the size the scene was drawn at. All work before
// them has to be waited for. They are good until the next frame is recorded.
struct Guides {
    VkImage depth = VK_NULL_HANDLE, motion = VK_NULL_HANDLE;
    VkExtent2D size = {};
    float jitter[2] = {};                 // Smooth::jitter
    bool fresh = false;                   // the picture does not go on from the last one
    std::optional<extras::TemporalCamera> camera;   // nothing: it has no place, or a depth of another kind
};

class Smooth {
public:
    bool init(const Shared& shared);
    void shutdown();
    void discard() { mask_ready_ = false; marked_at_ = 0; }   // recorded commands did not reach the queue
    void try_again() { guides_failed_ = false; }              // of what failed, some may have failed for lack of memory
    void idle(uint64_t frame);                                // gives back what only some frames need and none has needed for long
    VkDescriptorSetLayout motion_layout() const { return motion_layout_; }
    // Where the picture is moved in a frame, in pixels of the scene, x to the right and y down.
    static void jitter(uint64_t frame, VkExtent2D render, VkExtent2D out, float (&px)[2]);

    // Writes the motion target. depth is the scene's in SHADER_READ_ONLY_OPTIMAL. still: the scene's camera without jitter (the last frame's
    // is in the uniforms). followed: false when the camera cannot be followed, then everything counts as standing still.
    // trails: only as the motion blur wants it (Part::own_trails). motion_of_the_rest adds the others for the upscaler.
    bool motion(Context& c, VkImageView depth, const float* still, const gfx::Buffer& uniforms, bool& followed, bool trails = false, bool water = false);
    void motion_of_the_rest(Context& c);
    // The picture at size out from the scene (colour and depth, a kDepthFormat, in SHADER_READ_ONLY_OPTIMAL). fresh: it does not go on from the last one.
    // Returns a view in SHADER_READ_ONLY_OPTIMAL, or null: nothing was made.
    // still: the camera without its jitter, as for motion.
    VkImageView record(Context& c, VkImageView color, const gfx::Image& depth, const float* still, VkExtent2D out, const Smoothing& s, const float (&jitter)[2], bool fresh);
    // It is known before the frame that record will give nothing: there was no memory a moment ago. Then no jitter either.
    bool waits(uint64_t frame, VkExtent2D render, VkExtent2D out, render_status::Backend upscaler) const;
    const gfx::Image& motion_image() const { return motion_; }
    VkImageView motion_view() const { return motion_.view; }   // after motion, in SHADER_READ_ONLY_OPTIMAL
    render_status::Backend ran() const { return ran_; }     // the last one
    // After record, when Smoothing::guides was set. still: as there.
    bool guides(const Context& c, const float* still, Guides& out) const;

private:
    void begin_motion(Context& c, bool anew);
    void end_motion(Context& c);
    bool image(const Context& c, gfx::Image& i, NotMade& none, VkExtent2D e, VkFormat f, VkImageUsageFlags usage, const char* name);
    bool prepare(Context& c, VkImageView color, VkImageView depth, bool alone = false);   // fills inputs_, once a frame. alone: only the colour
    const gfx::Image* mask(Context& c, VkImageView color, const float (&jitter)[2], bool fresh, bool always, bool& colored);   // for sdk. Null: nothing is to be masked. colored: the colour is prepared, set where this did it
    bool give_guides(Context& c, VkImageView depth);          // depth and motion of inputs_ alone, once a frame
    bool sdk(Context& c, VkImageView color, const gfx::Image& depth, const float* still, VkExtent2D out, const Smoothing& s, const float (&jitter)[2], bool fresh, float ms);
    bool built_in(Context& c, VkImageView color, VkImageView depth, VkExtent2D out, const Smoothing& s, const float (&jitter)[2], bool fresh);

    const Shared* shared_ = nullptr;
    VkDescriptorSetLayout motion_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout camera_layout_ = VK_NULL_HANDLE;
    VkPipeline camera_ = VK_NULL_HANDLE;
    VkSampler sampler_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout mask_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout mask_pipe_layout_ = VK_NULL_HANDLE;
    VkPipeline mask_pipe_ = VK_NULL_HANDLE, mask_color_pipe_ = VK_NULL_HANDLE;   // the second one prepares the colour on its way
    VkPipelineLayout guides_layout_ = VK_NULL_HANDLE;
    VkPipeline guides_pipe_ = VK_NULL_HANDLE;
    bool guides_failed_ = false;          // then frame generation gets the full copy
    bool water_ready_ = false;
    SlotSets water_sets_, motion_sets_, taau_sets_, prep_sets_, color_sets_, mask_sets_;
    bool prep_ready_ = false, taau_ready_ = false;   // its two sets are made on first use
    NotMade no_motion_, no_inputs_, no_output_, no_history_, no_mask_;   // each by itself: without the output of an SDK the built-in one still gets its try
    gfx::Image motion_, history_[2], inputs_[3], output_;   // inputs_: the colour for the SDKs, which must hold no wrong numbers, and depth and motion for frame generation
    gfx::Image mask_[2];                  // shaders/smooth_mask.comp, in GENERAL. They take turns
    uint32_t masked_ = 0;                 // the last one of them
    bool mask_ready_ = false;             // both are in GENERAL
    float mask_jitter_[2] = {};           // of the picture that the last mask is of
    bool mask_empty_ = false;             // the last one holds nothing
    uint64_t mask_used_ = 0;              // the last frame that had one
    uint64_t marked_at_ = 0;              // the last frame with light that runs
    gfx::Buffer no_exposure_;             // zero, for the built-in upscaler where the exposure is known without a buffer or not at all
    uint32_t next_ = 0;                   // the one of history_ that is written next
    render_status::Backend ran_ = render_status::Backend::Unknown, told_ = render_status::Backend::Unknown;
    uint64_t ran_at_ = 0, prepared_at_ = 0;   // the frame
    bool knows_white_ = false;            // the sets are for the pass that is told the exposure
    std::chrono::steady_clock::time_point last_ = {};
};

}  // namespace nxrt::own
