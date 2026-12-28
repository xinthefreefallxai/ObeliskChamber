// SPDX-License-Identifier: GPL-3.0-or-later
// The copy of the scene's colour for water that shows it bent (Context::behind_color), made only around where that water is seen. The graphics card
// finds out in the same frame: the water is drawn once more before, without colour and without writing depth, and every pixel that the depth lets
// through marks its tile of the picture. The copy is a draw with one square for each tile, and those that no marked tile can look at are left out.
// How far the waves bend the view is known (Part::reads_behind_color). A view whose water is all behind walls copies nothing. Nothing of an earlier
// frame decides what is copied, so a camera that turns shows no old picture. Where water fills most of the picture, finding out costs more than it
// saves: then all of it is copied, which is always right, and now and then a frame asks again.
#pragma once
#include <algorithm>

#include "own_part.h"

namespace nxrt::own {

// How the picture is cut into tiles of 1 << shift pixels, and how many tiles a pixel can look away from its own.
struct SeenTiles {
    static constexpr uint32_t kMost = 128;                // in a row and in a column
    static constexpr int kAround = 4;                     // shaders/seen_copy.vert looks at these for each tile
    uint32_t shift, count[2];
    int around[2];
    // reach: as SeenCopy::start has it.
    SeenTiles(uint32_t width, uint32_t height, float reach, uint32_t least = 6) : shift(least) {
        const uint32_t size[2] = {width, height};
        for (;; ++shift) {
            for (int i = 0; i < 2; ++i) {
                const float away = std::min(reach, 1.0f) * static_cast<float>(size[i]) + 2;       // two pixels more: the copy is read between pixels
                count[i] = ((size[i] - 1) >> shift) + 1;
                around[i] = static_cast<int>(away) / (1 << shift) + 1;
            }
            if (std::max(count[0], count[1]) <= kMost && std::max(around[0], around[1]) <= kAround) return;
        }
    }
};

class SeenCopy {
public:
    // False: the graphics card cannot do it (or [gfx] own_copy_where_seen is off), and the caller copies always.
    bool init(const Shared& shared);
    void shutdown();
    void discard() { std::fill_n(used_, kSlots, false); } // the last recorded commands did not reach the queue
    bool ready() const { return pipe_ != VK_NULL_HANDLE; }
    // Once in a frame with such water, before everything else here: whether to find out where it is seen. False: copy all of it. In c.stats what became
    // of the copy that had this slot before.
    bool asks(Context& c);
    // Outside a render pass, before what marks. Sets c.seen_marks. reach: how far from its
    // own place a pixel reads the copy, as a share of the picture's width and of its height.
    void start(Context& c, float reach);
    // Outside a render pass, after what marks. The tiles of `scene` go into `to`. scene is a colour attachment before and after. to is in
    // SHADER_READ_ONLY_OPTIMAL after it, and holds nothing of use in the other tiles.
    void copy(const Context& c, const gfx::Image& scene, const gfx::Image& to);

private:
    const Shared* shared_ = nullptr;
    VkDescriptorSetLayout layout_ = VK_NULL_HANDLE;
    VkPipelineLayout pipe_layout_ = VK_NULL_HANDLE;
    VkPipeline pipe_ = VK_NULL_HANDLE;
    VkSampler sampler_ = VK_NULL_HANDLE;
    VkQueryPool queries_ = VK_NULL_HANDLE;                // one for each slot: how much was copied
    gfx::Buffer marks_;                                   // shaders/seen_marks.glsl, one for each slot
    SlotSets sets_;
    uint32_t tiles_ = 0;                                  // of this frame's picture
    bool used_[kSlots] = {};                              // the slot's query was asked in its last frame
    float shown_[kSlots] = {};                            // of how many pixels
    bool whole_ = false;                                  // most of them were copied when it was last counted
    uint64_t again_ = 0;                                  // with it: the frame that asks again
};

// For tests. clear: the target of the copy starts magenta each time. nothing_seen: nothing is drawn that marks. small: tiles of 4 pixels. most: a larger share of
// the picture than this is copied whole from then on.
struct SeenCopyTest { bool clear = false, nothing_seen = false, small = false; float most = 2.0f / 3; };
extern SeenCopyTest seen_copy_test;

}  // namespace nxrt::own
