// SPDX-License-Identifier: GPL-3.0-or-later
// Our own renderer's crowds: thousands of people in the stands of an arena, each a flat picture that faces the camera. A game module fills them
// (ObeliskChamber_own_crowd.cpp), src/gfx/own/own_crowd.cpp draws each crowd with one draw.
#pragma once
#include <cstdint>
#include <memory>
#include <vector>

namespace nxrt::own {

// As shaders/crowd.vert has it.
struct CrowdPerson {
    float world[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};   // rows. The origin is the middle of the picture
    // Linear colours for the three parts of the picture that have none of their own. The fourth ones: how far the person is turned about the vertical
    // axis, in whole turns; nothing; and the first of the movement's pictures.
    float colors[3][4] = {};
};
static_assert(sizeof(CrowdPerson) == 96);

struct Crowd {
    // Textures with layers, as handles (own_materials.h). A layer is one moment of the movement. It has a cell for each direction the person can be seen
    // from: `columns` around, `rows` by height. The alpha of `normal` says which of a person's colours is there: up to 0.3 the third, up to 0.6
    // the second, up to 0.8 the first, above it the picture's own.
    uint64_t color = 0, normal = 0;
    float size[2] = {1, 1}, pivot[2] = {};
    uint32_t columns = 1, rows = 1;
    uint32_t pictures = 1, first_picture = 0;
    float speed = 0;                      // pictures in a sixtieth of a second
    uint64_t stamp = 0;                   // the same for the same people
    std::shared_ptr<const std::vector<CrowdPerson>> people;
    bool operator==(const Crowd&) const = default;   // with the same list, not one that is alike
};
inline constexpr uint32_t kMostCrowds = 8, kMostPeople = 1u << 16;   // that are drawn, and in one crowd

}  // namespace nxrt::own
