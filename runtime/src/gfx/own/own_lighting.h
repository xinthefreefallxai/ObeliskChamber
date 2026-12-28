// SPDX-License-Identifier: GPL-3.0-or-later
// Set 2 of our own renderer: the scene's light and cached sun shadow maps (shaders/lighting.glsl).
#pragma once
#include <array>
#include <vector>

#include "own_lamp_shadows.h"
#include "own_part.h"

namespace nxrt::own {

class Lighting {
public:
    bool init(const Shared& shared);
    void shutdown(const Shared& shared);
    void select_light(FrameScene& scene, uint64_t number);
    void prepare(Context& c);
    VkImageView dome(Context& c, const Light& light);   // the shares of the light from above and from below, for this frame. Before or after prepare
    void discard();                     // command buffer was dropped
    VkDescriptorSetLayout layout() const { return layout_; }
    VkDescriptorSet set(const Context& c) const { return sets_[c.slot]; }
    bool meter_incomplete(const Context& c) const { return meter_incomplete_[c.slot]; }
    VkDescriptorSet meter_set(const Context& c) const { return sets_[(meter_rooms_[c.slot] ? 2 * kSlots : 0) + c.slot]; }

private:
    struct Cascade {
        gfx::Image still, live, scenery;  // third only for moving scenery together with people
        float clip[12] = {};             // rows, orthographic, reversed Z
        uint64_t last_draw = 0, casters = 0, retry_at = 0;
        uint32_t retry_delay = 0;
        uint64_t scenery_retry_at = 0;
        uint32_t scenery_delay = 0;
        bool readable = false, overlay = false;
        bool live_bound[kSlots] = {};
    };
    void render(Context& c, uint32_t index, bool moving, bool people = false, VkImageView target = VK_NULL_HANDLE);
    void update_live(Context& c, uint32_t index, const gfx::Image& base, const gfx::Image& target, bool people);
    LampShadows lamps_;
    void prepare_dome(Context& c, const Light& light);
    void bind_people(Context& c, const std::array<VkImageView, 2>& maps);
    void bind_map(uint32_t slot, uint32_t index, bool live);
    // The five sun maps, then the two near ones as people see them: which depths were measured, and since which frame they are the same.
    static constexpr uint32_t kBounds = 7;
    struct Bounded {
        VkImageView from = VK_NULL_HANDLE;
        uint64_t drawn = 0;
        bool operator==(const Bounded&) const = default;
    };
    void bind_bounds(VkDescriptorSet set, VkImageView view);
    void measure_bounds(Context& c, const std::array<Bounded, kBounds>& wanted, const float (*level)[4]);

    VkDescriptorSetLayout layout_ = VK_NULL_HANDLE;
    VkSampler depth_sampler_ = VK_NULL_HANDLE, probe_sampler_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout bounds_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout bounds_pipe_layout_ = VK_NULL_HANDLE;
    VkPipeline bounds_pipe_ = VK_NULL_HANDLE;
    SlotSets bounds_sets_;
    gfx::Image empty_cube_, empty_mask_, dome_;
    gfx::Buffer dome_upload_[kSlots];
    std::shared_ptr<const Dome> dome_source_;
    bool dome_ready_ = false;
    uint32_t dome_frames_ = 0, dome_missing_ = 0, dome_changes_ = 0;
    bool cube_ready_ = false;
    uint32_t scenery_failed_ = 0, scenery_waits_ = 0;
    uint32_t clouds_ = 0;
    uint32_t probes_ = 0, missing_ = 0, reused_ = 0, defaults_ = 0;
    uint32_t rooms_ = 0, rooms_missing_ = 0, mirrored_ = 0;   // of all frames since the last report
    SlotSets sets_;
    gfx::Buffer meter_uniforms_[kSlots];
    bool meter_rooms_[kSlots] = {};
    bool meter_incomplete_[kSlots] = {};
    uint32_t fixed_views_ = 0, fixed_rows_ = 0, missing_lists_ = 0, missing_cubes_ = 0;
    gfx::Buffer uniforms_[kSlots], local_[kSlots], capsules_[kSlots];
    const Shared* shared_ = nullptr;
    // A slot keeps the depths referenced by its submitted descriptors until its fence.
    // A resolution change never waits for the device or mutates a busy slot.
    struct SunMaps {                     // the two closest
        gfx::Device& dev;
        gfx::Image bounds;               // kBounds layers, one point for each 8 x 8 of a map
        VkImageView bounds_view = {};    // of the first five
        std::array<Bounded, kBounds> bounded{};
        bool ready = false;              // the bounds have their layout
        std::array<Cascade, 2> cascades;
        uint32_t edge = 0;
        explicit SunMaps(gfx::Device& d) : dev(d) {}
        bool create(uint32_t size);
        ~SunMaps();
    };
    struct FarMaps {                     // the others, of the same size
        gfx::Device& dev;
        std::array<Cascade, 3> cascades; // without images of their own
        gfx::Image image;                // a layer for each
        VkImageView layers[3] = {}, view = {};
        uint32_t count = 0, edge = 0;
        bool ready = false;
        explicit FarMaps(gfx::Device& d) : dev(d) {}
        bool create(uint32_t size, uint32_t layers_wanted);
        ~FarMaps();
    };
    static constexpr uint32_t kMaps = 5;
    std::shared_ptr<SunMaps> maps_, bound_[kSlots];
    std::shared_ptr<FarMaps> far_, bound_far_[kSlots];
    std::shared_ptr<FarMaps> far_maps(uint32_t size, uint32_t count);
    Cascade& cascade_of(uint32_t i) { return i < 2 ? maps_->cascades[i] : far_->cascades[i - 2]; }
    SunLayout last_fits_;                // of the frame before, as the view had them
    uint32_t turn_ = 0;                  // which of the maps that take turns had this frame's
    uint32_t requested_edge_ = 0, requested_far_ = 0;
    uint32_t smaller_frames_ = 0;
    uint64_t retry_maps_ = 0;
    void select_maps(Context& c);
    uint32_t far_maps_ = 0, far_draws_ = 0;
    struct Tile { uint64_t actor = 0; uint32_t size = 0; };
    std::array<Tile, 16> last_sizes_{};
    gfx::Image personal_;                // one depth tile per visible actor, native slot order
    uint64_t personal_retry_at_ = 0;
    uint32_t personal_delay_ = 0, personal_failed_ = 0, personal_waits_ = 0;
    uint32_t self_maps_ = 0, self_draws_ = 0;
    std::vector<ShadowCasters> parts_;
    std::shared_ptr<const Light> last_light_;
    uint64_t last_read_ = 0;
    uint32_t redraws_ = 0, copies_ = 0, dropped_ = 0, draws_ = 0;
};

}  // namespace nxrt::own
