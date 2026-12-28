// SPDX-License-Identifier: GPL-3.0-or-later
// Rounded occluders of one view, copied before the game updates the pose.
#pragma once
#include <cstdint>
#include <vector>

namespace nxrt::own {

inline constexpr uint32_t kMaxCapsules = 256;  // the game's 8 words of 32 objects per cell
struct Capsule {
    float center[3], falloff;      // world centre, local fade distance beyond the surface
    float core[3], radius;         // local box half sizes after rounding
    float local[3][4];             // world to local
    float reach[3], strength;      // conservative world half sizes, visibility loss at contact
    bool operator==(const Capsule&) const = default;
};
static_assert(sizeof(Capsule) == 96);

// Set 2, binding 8. The same tile and depth coordinates as the lamp grid. The last
// array tells a pixel which of the eight mask words might have a capsule in it.
struct CapsuleGrid {
    Capsule records[kMaxCapsules];
    uint32_t mask[32 + 18 + 32][8];
    uint32_t words[32 + 18 + 32];
};

// Returns the number of visible records. No writes at all for an empty view.
uint32_t bin_capsules(const float* clip, float y_sign, const std::vector<Capsule>& capsules, CapsuleGrid& grid);

}  // namespace nxrt::own
