// SPDX-License-Identifier: GPL-3.0-or-later
// Our own renderer's surroundings: the light that comes from all around a place, as two cubes, one for what is rough and one for what mirrors.
// A room or a bay of the sea has its own pair, in a box. Outside of the boxes the whole place's pair counts.
#pragma once
#include <cstdint>

namespace nxrt::own {

struct Surroundings {
    static constexpr uint32_t kMaxBoxes = 8;   // as many as the game shades with at once
    // Cubes are given like the textures of a material (own_materials.h): the game's handle, with texture_tag in the upper 32 bits.
    struct Box {
        float center[3] = {}, half[3] = {};    // along the world's axes
        float fade_below[3] = {}, fade_above[3] = {};   // 1 / how far past a side its light still reaches
        float weight[2] = {1, 1};              // of its light against that of the whole place, for what is outdoors and for what is indoors.
                                               // Material::indoors tells which, and what lies between the two gets both
        float walls[2][3] = {};                // two opposite corners of the room that `mirrored` shows
        bool has_walls = false;                // what a surface mirrors is looked up where its way meets them, seen from the middle of the box
        uint64_t diffuse = 0, mirrored = 0;    // a fixed row may lack its diffuse cube while loading
        bool operator==(const Box&) const = default;
    };
    Box boxes[kMaxBoxes];
    Box fixed[kMaxBoxes];                 // the fixed meter's volumes, independent of camera culling
    uint32_t fixed_count = 0;
    bool fixed_read = false;               // empty after selection means whole place only, before selection this is false
    uint32_t count = 0;
    uint64_t mirrored = 0;                     // the whole place's. 0: none. Its other cube is Light::irradiance
    bool read = false;                         // the game's list was found
    uint32_t left_over = 0;                    // boxes in the list whose cubes belong to a place that is gone
    bool operator==(const Surroundings&) const = default;
};

}  // namespace nxrt::own
