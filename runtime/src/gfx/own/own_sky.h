// SPDX-License-Identifier: GPL-3.0-or-later
// What the sky (own_effects.cpp) and the fog in the last step (own_final.cpp) share: the picture's rays and the scene's unit of light.
#pragma once
#include <algorithm>
#include <cmath>
#include <span>

#include "own_part.h"

namespace nxrt::own {

// The direction in the world for a place on the picture, x and y in clip space: middle + x * right + y * up. Its length is such that the
// world position at clip w is eye + w * direction; w follows from the depth: w = depth_scale / (depth - depth_offset).
struct ViewRays {
    float middle[3] = {}, right[3] = {}, up[3] = {};
    float depth_scale = 0, depth_offset = 0;
    bool ok = false;
};
inline ViewRays view_rays(const FrameUniforms& u) {   // ok is false for a camera that makes no sense
    constexpr float kMost = 1e9f;
    const auto sane = [](std::span<const float> v) { return std::all_of(v.begin(), v.end(), [](float f) { return std::abs(f) <= kMost; }); };   // NaN is not
    if (!sane(u.clip) || !sane(u.eye)) return {};
    const float *a = u.clip, *b = u.clip + 4, *z = u.clip + 8, *w = u.clip + 12;
    const auto cross = [](const float* p, const float* q, double (&o)[3]) {
        for (int i = 0; i < 3; ++i) o[i] = static_cast<double>(p[(i + 1) % 3]) * q[(i + 2) % 3] - static_cast<double>(p[(i + 2) % 3]) * q[(i + 1) % 3];
    };
    double bw[3], wa[3], ab[3];
    cross(b, w, bw);
    cross(w, a, wa);
    cross(a, b, ab);
    const double det = a[0] * bw[0] + a[1] * bw[1] + a[2] * bw[2];
    ViewRays r;
    if (!(std::abs(det) > 1e-12)) return r;
    for (int i = 0; i < 3; ++i) {
        r.right[i] = static_cast<float>(bw[i] / det);
        r.up[i] = static_cast<float>(wa[i] / det);
        r.middle[i] = static_cast<float>(ab[i] / det);
        r.depth_scale += z[i] * u.eye[i];
        r.depth_offset += z[i] * r.middle[i];
    }
    r.depth_scale += z[3];
    const auto seen = [](const float (&v)[3]) { return std::hypot(v[0], v[1], v[2]) > 1e-9f; };
    r.ok = sane(r.middle) && sane(r.right) && sane(r.up) && std::abs(r.depth_scale) <= kMost && std::abs(r.depth_offset) <= kMost &&
           seen(r.middle) && seen(r.right) && seen(r.up);
    return r;
}

// Without final effects the lighting pass applies the light estimate itself.
// Final reports a multiplier of one in that case, which is only the last step.
inline float surface_exposure(const Context& c) {
    if (c.scene->effects && c.exposure > 0) return c.exposure;
    const auto& light = c.scene->light;
    return light && light->exposure > 0 && std::isfinite(light->exposure) ? light->exposure : 1.0f;
}

// The factor from the game's units of light, in which own::Sky, own::Fog and the exposure's limits are, to those the scene is drawn in. Our
// lighting shader multiplies a colour with the light that falls on it. The game also divides by pi, as a matt surface does. The light that was
// read from the game is in its units, and the lighting leaves the exposure to the final step. Without it there is our stand-in light, about 1
// where the game's sunlight is about 2300.
inline float light_scale(const std::shared_ptr<const Light>& light) {
    constexpr float kPi = 3.14159265f;
    return light ? kPi : kPi / 2300.0f;
}

}  // namespace nxrt::own
