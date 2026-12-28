// SPDX-License-Identifier: GPL-3.0-or-later
// Set 1 of our own renderer, for every part (shaders/material.glsl): one table with the game's textures and one list with the materials that
// use them. A shader reads any of them by number, so nothing is bound for a draw.
//
// There is one set for each frame in flight, and only the set of the frame being recorded is written: no earlier frame can still read it.
#pragma once
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "own_part.h"

namespace nxrt::own {

// Which pictures stay away, each of them told once: the count alone does not say what a surface lacks. One that is only late is not told.
class LongMissing {
public:
    static constexpr uint32_t kFrames = 120, kPause = 4;  // presented frames: so many in a row, and so far apart they are still in a row
    static constexpr size_t kWaiting = 512, kNames = 24;
    // It is missing in presented frame `now`. True: tell it now.
    bool tell(uint64_t handle, uint32_t now);
    bool full() const { return named_ == kNames; }        // no more are told

private:
    struct Wait { uint32_t frames = 0, last = 0; bool named = false; };
    std::unordered_map<uint64_t, Wait> waiting_;
    size_t named_ = 0;
    uint32_t cleaned_ = ~0u;                              // the frame that last looked for what no longer waits
};

// How many textures the table can hold on a card. after_bind: only in a set whose descriptors may be written after it is bound. We never do that, but such
// sets have limits of their own, and there are drivers (Intel's for Windows) that allow a stage 64 textures in the others and very many in these.
struct TableSize {
    uint32_t textures = 0;                                // 0: the card cannot have such a table
    bool after_bind = false;
};
TableSize table_size(const VkPhysicalDeviceLimits& limits, const VkPhysicalDeviceVulkan12Properties& after, const VkPhysicalDeviceVulkan12Features& can);
extern bool all_common_for_test;                         // every material counts as common, so that a test sees what their program does not know

class Textures {
public:
    bool init(const Shared& shared);                      // false too on a card without such a table: most of a scene would be missing
    void shutdown(const Shared& shared);
    void prepare(Context& c);                             // before the parts' prepare
    // Both are for a part's prepare. The number of a texture this frame, and that of the first of `list` (the others follow it).
    uint32_t texture(Context& c, uint64_t handle);        // 0: none, or it cannot be read now
    uint32_t materials(Context& c, const std::vector<Material>& list);
    bool finish(Context& c);                              // after the parts' prepare: writes the frame's set. False: no memory
    VkDescriptorSetLayout layout() const { return layout_; }
    VkDescriptorSet set(const Context& c) const { return sets_[c.slot]; }
    const gfx::Buffer& material_list(const Context& c) const { return buffers_[c.slot]; }   // after finish
    // True once init has worked: a GPU that cannot index a table of textures keeps the game's picture. So the shaders with OWN_NO_TEXTURES are never used.
    bool indexed() const { return capacity_ != 0; }
    // What place 0 of the table holds in every frame: one white texel. No shader may ask for it, since 0 means "none", but one that forgets to look
    // reads this and not a descriptor that nobody wrote, which can take the graphics card's driver down. With [gfx] own_loud_gaps it is magenta.
    // The same for a part's own table; volume: of 3D textures.
    VkDescriptorImageInfo gap(bool volume = false) const { return {gap_sampler_, gaps_[volume].view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}; }
    // Whether it is a material that has none of what kCommon in shaders/world_surface.glsl leaves out, and none of what kOneLayer does.
    bool common(uint32_t material) const {
        if (all_common_for_test) return true;
        const GpuMaterial& m = list_[material];
        return !m.tiled && !m.pattern && !m.ground_color && !(m.flags & (32 | 2048)) && m.sway <= 3;
    }
    bool one_layer(uint32_t material) const {
        const GpuMaterial& m = list_[material];
        return common(material) && !m.blend && !m.glow[0] && !m.glow[1] && !m.glow[2];
    }
    // As one_layer, but it may glow.
    bool one_picture(uint32_t material) const { return common(material) && !list_[material].blend; }
    bool has_color(uint32_t material) const { return list_[material].color[0] != 0; }   // its first layer's, this frame
    // Cache invalidation for cut-out shadows. A late or replaced first layer changes the silhouette.
    uint64_t alpha_version(uint32_t material) const {
        const uint32_t n = list_[material].color[0];
        return n ? ((uint64_t{n} << 32) | entries_[n].version) ^ (entries_[n].picture.content * 1099511628211ull) : 0;
    }

private:
    struct Entry {
        uint64_t handle = 0;
        Picture picture;
        uint64_t used = 0;                                // the last frame that asked for it
        uint32_t version = 0;                             // counts the pictures it had
        uint32_t written[kSlots] = {};                    // the version in each set
    };
    // As shaders/material.glsl has it.
    struct GpuMaterial {
        uint32_t color[kMaxLayers], normal[kMaxLayers];
        uint32_t surface[3], mask;
        float uv_scale[kMaxLayers][2], normal_scale[kMaxLayers];
        float added[3], occlusion_power;
        float glow[3], glow_albedo;
        uint32_t blend, id, cut_out, back_turns;
        float surface_scale[2], tiling[2];
        uint32_t detail_normal;
        float detail_normal_scale;
        uint32_t glow_mask, pattern;
        uint32_t tiled, sway, flags, ground_color;
        uint32_t ground_height, ground_normal;
        float ground_rate[2], ground_place[4];
        float reflectance, indoors, whole, fades_near;
        float extra[16];
    };
    static_assert(sizeof(GpuMaterial) == 304);
    bool make_gaps();
    uint32_t room(uint64_t frame);                        // an entry that this frame does not use yet, 0: none

    gfx::Device* dev_ = nullptr;
    VkDescriptorSetLayout layout_ = VK_NULL_HANDLE;
    SlotSets sets_;
    gfx::Image gaps_[2];                                  // flat, volume
    VkSampler gap_sampler_ = VK_NULL_HANDLE;
    Shortage no_list_;
    gfx::Buffer buffers_[kSlots];
    Retired* retired_ = nullptr;
    bool full_ = false;                                   // this frame uses every entry
    bool told_full_ = false;                              // in the log, once for each start
    std::unordered_set<uint64_t> missing_;                // this frame's handles without an entry
    uint32_t capacity_ = 0;                               // of the table
    std::vector<Entry> entries_;                          // entry 0 stands for "none": gap()
    std::unordered_map<uint64_t, uint32_t> by_handle_;
    std::vector<uint32_t> used_;                          // this frame's entries that can be read
    std::vector<GpuMaterial> list_;                       // this frame's
    std::vector<VkDescriptorImageInfo> images_;
    std::vector<VkWriteDescriptorSet> writes_;
};

}  // namespace nxrt::own
