// SPDX-License-Identifier: GPL-3.0-or-later
// Two pictures of the solid scene and the light lost from it before the sky and see-through things go on.
#pragma once
#include "nxrt/own_surfaces.h"
#include "own_part.h"
#include "own_spots.h"
#include "own_targets.h"
#include "own_projected_marks.h"

namespace nxrt::own {

// From the eye to what a pixel shows: (origin + dx * x + dy * y) times the distance along the view, which is origin[3] / depth. dx[3], dy[3]: focal lengths in pixels.
struct Rays { float dx[4], dy[4], origin[4]; };
bool rays_of(const Context& c, Rays& rays);   // false: not a camera that we know how to turn round

class Surfaces {
public:
    bool init(const Shared& shared);
    void shutdown();
    static bool has_caster(const FrameScene& scene);
    void retire(const Context& c);
    // Before drawing solids. True adds two RGBA8 attachments to the scene and requires apply afterwards.
    bool prepare(Context& c, const SurfaceSettings& settings, VkRenderingAttachmentInfo* extra, bool mask = false, bool shadows = true);
    // Outside rendering. Colour and depth are attachments on entry and on return.
    bool shadows() const { return shadows_; }
    bool corners() const { return shadows_ && push_.corners[3] > 0; }
    // Outside rendering, before people are drawn: what the corners need of the depth. The depth is an attachment on entry and on return. Null: no memory.
    const gfx::Image* ground(Context& c, const gfx::Image& depth);
    // ground: that, or depth where there are no people. Null: it is not known what they hide.
    void apply(Context& c, const gfx::Image& color, const gfx::Image& depth, bool early_edges = true, const gfx::Image* ground = nullptr);
    bool no_memory() const { return retry_ != 0; }   // the last prepare that needed the pictures had none for them
    void late_edges(Context& c, const gfx::Image& color, const gfx::Image& depth);
    const gfx::Image& surface_picture() const { return surface_; }   // after apply, alpha >= 0.5 marks people

private:
    void paint(Context& c, const gfx::Image& color, const gfx::Image& depth, bool shadows, bool edges, const gfx::Image* ground = nullptr);
    const Shared* shared_ = nullptr;
    VkDescriptorSetLayout inputs_ = VK_NULL_HANDLE;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkPipeline sample_ = VK_NULL_HANDLE, apply_ = VK_NULL_HANDLE, ground_pipe_ = VK_NULL_HANDLE;
    VkSampler sampler_ = VK_NULL_HANDLE;
    VkSampler linear_ = VK_NULL_HANDLE;
    VkImageView overhead_ = VK_NULL_HANDLE;
    uint32_t missing_ = 0;
    struct Area { float eye[4], uv[4], height[4], layers[4], more[4]; };
    gfx::Buffer areas_[kSlots];
    SlotSets sets_;
    gfx::Image surface_, shares_, shade_, dark_, ground_;   // dark_: what the spots on the ground take. ground_: every other pixel of the depth without people
    struct Push {
        float dx[4], dy[4], origin[4];     // world ray for a pixel, and projection scales and near plane
        float area[4], corners[4], light[4], contact[4], fade[4];
    } push_ = {};
    uint32_t skipped_ = 0;
    bool shadows_ = false, has_spots_ = false;
    Spots spots_;
    ProjectedMarks marks_;
    uint64_t used_ = 0, retry_ = 0, dark_used_ = 0, ground_used_ = 0;
    VkExtent2D failed_ = {};
    NotMade no_dark_, no_ground_;
    bool camera(const Context& c, const SurfaceSettings& settings);
    bool target(const Context& c, gfx::Image& image, VkExtent2D size, VkFormat format, const char* name);
};

}  // namespace nxrt::own
