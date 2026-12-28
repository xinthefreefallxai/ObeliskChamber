// SPDX-License-Identifier: GPL-3.0-or-later
// Both a placed spot and a mark from an effect project a texture in a box.
// Its axes include the scale. Their duals recover local coordinates even
// with a reflection or non-uniform scale in a parent transform.
#pragma once
#include <cmath>

namespace nxrt::own {
inline bool box_coordinates(const float* origin, const float* x, const float* y, const float* z, float (&rows)[12], bool& mirrored) {
    const float* axes[] = {x, y, z};
    for (unsigned i = 0; i < 3; ++i) {
        const auto a = axes[(i + 1) % 3], b = axes[(i + 2) % 3];
        const float n[] = {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
        const auto dot = [&](const float* v) { return v[0] * n[0] + v[1] * n[1] + v[2] * n[2]; };
        const float volume = dot(axes[i]);
        if (!std::isfinite(volume) || volume == 0) return false;
        mirrored = volume < 0;
        for (unsigned j = 0; j < 4; ++j) {
            const float v = (j == 3 ? -dot(origin) : n[j]) / volume;
            if (!std::isfinite(v)) return false;
            rows[i * 4 + j] = v;
        }
    }
    return true;
}
} // namespace nxrt::own
