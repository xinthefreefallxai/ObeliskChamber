// SPDX-License-Identifier: GPL-3.0-or-later
// Static sun casters of WorldPart, sharing its sorted instances and texture table.
#pragma once
#include <map>
#include <vector>

#include "own_caster_box.h"
#include "own_part.h"

namespace nxrt::own {

class WorldShadows {
public:
    struct Item {
        uint32_t draw = 0;                // in the camera or sun list
        bool cut_out = false;
        uint32_t base = 0;                // in the sorted instance stream
        uint32_t first = 0, count = 0;    // in Scene::instances: those of the draw that mirror alike
        bool two_sided = true, mirrored = false;
        bool holes = false;               // in the camera's picture: cut out, or fading
        bool baked = false;               // pictures move it (Sway)
        bool sways = false;               // cloth or leaves in the wind. Their shadows move in the three nearest maps
        uint32_t shape = 0;               // of the draw's geometry (GeometryNumbers). Equal for equal geometry, in this frame
    };
    void init(const Shared& shared, VkDescriptorSetLayout instances);
    void shutdown();
    void try_again() { std::erase_if(pipelines_, [](const auto& p) { return !p.second; }); }   // Part::try_again
    ShadowCasters casters(const Context& c, const ShadowView& view, std::span<const Item> items, uint32_t first_material) const;
    struct Push { float clip[12]; uint32_t first_material; float time, left, reserved, wind[4]; };   // as in shaders/shadow_position.glsl and shadow_fade.frag. draw sets the clip and what is left
    void draw(Context& c, const ShadowView& view, std::span<const Item> items, VkDescriptorSet instances,
              const gfx::Buffer& zero, Push push);

private:
    struct Key {
        uint32_t position, uv;            // uv: of a surface with holes. pictures: of what they move, the second uv
        uint32_t pictures;
        uint32_t loose, normal;           // of what sways, else 0: the second uv and the normal
        bool strip;
        bool fades = false;               // a thing that takes its shadow with it
        auto operator<=>(const Key&) const = default;
    };
    struct Batch {
        VkPipeline pipeline;
        Range indices;
        VkBuffer buffers[4];
        VkDeviceSize offsets[4], strides[4], sizes[4];
        uint32_t bindings, count, first, instances;
        float left;                       // shadow_left
        int32_t base;
        VkIndexType type;
    };
    VkPipeline pipeline(const Key& key, const ShadowView& view);
    void batches(Context& c, const ShadowView& view, std::span<const Item> items, const gfx::Buffer& zero);

    const Shared* shared_ = nullptr;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkShaderModule vs_ = VK_NULL_HANDLE, vs_cut_ = VK_NULL_HANDLE, vs_baked_ = VK_NULL_HANDLE, vs_sway_ = VK_NULL_HANDLE, vs_sway_cut_ = VK_NULL_HANDLE,
                   fs_cut_ = VK_NULL_HANDLE, fs_fade_ = VK_NULL_HANDLE, fs_fade_cut_ = VK_NULL_HANDLE;
    std::map<Key, VkPipeline> pipelines_;
    bool ahead_ = false;                  // the other kinds have been ordered
    std::vector<Batch> batches_;
    struct Motion {
        uint64_t id = 0, transform = 0, seen = 0, until = 0;
    };
    mutable std::vector<Motion> history_;
    mutable std::vector<uint8_t> layers_;  // in sorted instance order, 0 outside, 1 static, 2 moving
    bool moving(const Instance& instance, uint64_t frame) const;
    // What is the same for all maps of a picture, by the first that asks. In sorted instance order.
    enum : uint8_t { kAsked = 1, kMoves = 2, kSummed = 4 };
    mutable std::vector<uint8_t> known_;
    mutable std::vector<uint64_t> sums_;  // with kSummed: of its mesh, place and silhouette
    mutable uint64_t known_in_ = 0;       // the frame
    mutable const Item* known_of_ = nullptr;
    bool retry_ = false;
};

}  // namespace nxrt::own
