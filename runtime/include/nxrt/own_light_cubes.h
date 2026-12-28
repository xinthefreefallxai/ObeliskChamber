// SPDX-License-Identifier: GPL-3.0-or-later
// What our own renderer makes the light cubes of a place's rooms from ([gfx] own_light_cubes, gfx/own/own_light_cubes.h). The cubes themselves are in
// Surroundings: one for what is rough and one for what mirrors, for each room and for the whole place.
#pragma once
#include <array>
#include <cstdint>
#include <memory>
#include <vector>

#include "nxrt/own_effects.h"

namespace nxrt::own {

// What is seen from the middle of a room, on six square faces. The first four are +x, -x, +y and -y, then the world's -z and its +z: a cube is read with
// (x, y, -z). Each picture has a word for each texel, face after face and row after row.
struct RoomPictures {
    static constexpr uint32_t kEdge = 64, kTexels = 6 * kEdge * kEdge, kPictures = 3;
    // The surface's colour as sRGB, whose alpha is 0 where the sky is seen. Its normal, 10 bits for each axis. How much of the sun reaches it at eight hours
    // of the day, 4 bits for each, the earliest lowest.
    std::vector<uint32_t> texels;         // kPictures * kTexels
};

struct CubeRoom {
    uint64_t diffuse = 0, mirrored = 0;   // its cubes, as Surroundings names them
    std::shared_ptr<const RoomPictures> pictures;   // null: the sky is seen all around
    float open[6] = {1, 1, 1, 0, 1, 1};   // how much of the sky's light comes from +x, -x, +y, -y, +z and -z
    std::array<float, 27> lamps{};        // the light of lamps that do not change, as nine numbers for red, for green and for blue
    bool operator==(const CubeRoom&) const = default;
};

// The light of one moment. With it goes what Light has: the way to the sun and the light from above and below.
struct LightCubes {
    std::array<float, 3> sun{};           // its light in a room, before the scene's primaries. A place can have it otherwise than the light outside
    float hour = 0;                       // of the day, 0 to 24
    uint32_t hours[2] = {0, 1};           // the two stored ones around it, 0 to 7
    float hour_share = 0;                 // of the later
    // The sky as it lights a place, which is not always as it is seen: from straight up to straight down, before the scene's primaries and `saturation`.
    Ramp ramp;
    float saturation = 1;
    std::shared_ptr<const SkyGlow> glow[2];   // light around the sun, added to the ramp
    float glow_gain[2] = {};
    float sky = 1, sky_saturation = 1;    // the sky's light in the rooms: a factor, and once more how colourful it is
    std::vector<CubeRoom> rooms;
    bool operator==(const LightCubes&) const = default;
};
bool same_cubes(const LightCubes& a, const LightCubes& b);   // by what the pictures hold, where == asks whether they are the same ones

}  // namespace nxrt::own
