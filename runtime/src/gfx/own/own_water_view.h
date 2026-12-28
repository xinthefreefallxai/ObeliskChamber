// SPDX-License-Identifier: GPL-3.0-or-later
// Size and conservative visibility of the water reflection layer.
#pragma once
#include "nxrt/own_scene.h"
#include <algorithm>
#include <cmath>

namespace nxrt::own {
// Quarter, half, three quarters or full size. The game drops fractional pixels.
inline uint32_t water_dimension(uint32_t n, uint32_t resolution) {
    return std::max(n * (resolution + 1) / 4, 1u);
}

// Conservative test before starting a reflection pass. Keep unknown bounds and boxes
// intersecting the eye plane. The visible part of a split view starts at column zero.
inline bool water_in_view(const Bounds& box, const float* world, const float* clip, float right) {
    for (float e : box.extent)
        if (!(e >= 0)) return true;
    const auto outside = [&](unsigned row, float side, float w) {
        float plane[4];
        for (int i = 0; i < 4; ++i) plane[i] = side * clip[4 * row + i] + w * clip[12 + i];
        const auto local = [&](int i) { return plane[0] * world[i] + plane[1] * world[4 + i] + plane[2] * world[8 + i]; };
        float distance = local(3) + plane[3], radius = 0;
        for (int i = 0; i < 3; ++i) {
            const float a = local(i);
            distance += a * box.center[i];
            radius += std::abs(a) * box.extent[i];
        }
        return distance < -radius;
    };
    return !(outside(0, 1, 1) || outside(0, -1, right) || outside(1, 1, 1) || outside(1, -1, 1) ||
             outside(2, 1, 0) || outside(2, -1, 1));
}
}  // namespace nxrt::own
