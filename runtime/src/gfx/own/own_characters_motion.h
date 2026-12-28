// SPDX-License-Identifier: GPL-3.0-or-later
// The motion of the characters (own_motion.h): each mesh with its matrices of this frame and of the last one.
#pragma once
#include <vector>

#include "own_motion.h"

namespace nxrt::own {

class CharactersMotion {
public:
    bool init(const Shared& shared);
    void shutdown() { movers_.shutdown(); }
    void try_again() { movers_.try_again(); }
    void ahead() { movers_.ahead(); }
    void prepare(const Context& c, std::span<const CharacterMesh* const> meshes);   // the usable ones. Every frame, also without any
    void draw(Context& c, VkDescriptorSet motion, const gfx::Buffer& bones);        // bones: Characters::bones from offset 0

private:
    static constexpr uint32_t kStill = UINT32_MAX, kAsNow = kStill - 1;   // in GpuPose too, where they mean: it was not there, and: its bones are as they were
    struct Palette {
        uint32_t first = 0, count = 0;    // in the frame's Characters::bones
        uint32_t before = kStill;         // its first matrix in before_, when it moved
        bool fresh = false;               // it was not there in the last frame, or with other bones
        bool shared = false;              // different poses have this name
        bool looked = false;              // before is known
    };
    Movers movers_;
    ByKey<Palette> palettes_[2];          // for this frame and the last one
    uint32_t current_ = 0;
    uint64_t filled_ = 0;                 // the frame of palettes_[current_]
    std::vector<Bone> before_;
    struct GpuPose {                      // Pose of shaders/motion_characters.vert
        uint32_t first, count, influences, before;
        float outline;                    // its width, 0 for a part itself
        uint32_t edge;
        float back;                       // of the view
        uint32_t unused = 0;
    };
    std::vector<GpuPose> poses_;
    std::vector<Movers::Item> items_;
};

}  // namespace nxrt::own
