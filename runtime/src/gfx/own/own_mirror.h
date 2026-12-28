#pragma once
// How much of the light from all around a surface mirrors, as a small table for mirror.glsl: a surface that mirrors F0 when it is looked at straight
// on, and more towards its edge by Schlick's curve, mirrors F0 * (whole - edge) + edge ("Real Shading in Unreal Engine 4", Karis 2013). Computed
// for the model that the sun has too: GGX with Smith's shadowing of light and view together (Heitz 2014).
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace nxrt::own {
constexpr int kMirrorSteps = 16;       // a side; matches mirror.glsl. Largest error between the steps 0.018, near rough 0.1 seen from the side
struct MirrorShare { double edge, whole; };

// seen: the cosine between the normal and the way to the eye. Directions between them and the light are drawn as the surface's bumps lie.
inline MirrorShare mirror_share(double roughness, double seen, int samples = 4096) {
    const double a2 = std::pow(roughness, 4), side = std::sqrt(1 - seen * seen);
    MirrorShare sum = {};
    for (int i = 0; i < samples; ++i) {
        const double u = (i + 0.5) / samples, turn = 6.283185307179586 * std::fmod(i * 0.6180339887498949, 1.0);   // the golden ratio spreads them
        const double nh = std::sqrt((1 - u) / (1 + (a2 - 1) * u));
        const double vh = side * std::sqrt(std::max(0.0, 1 - nh * nh)) * std::cos(turn) + seen * nh, nl = 2 * vh * nh - seen;
        if (!(nl > 0) || !(vh > 0)) continue;
        const double part = 2 * nl * vh / (nh * (nl * std::sqrt(seen * seen * (1 - a2) + a2) + seen * std::sqrt(nl * nl * (1 - a2) + a2)));
        sum.whole += part / samples;
        sum.edge += part * std::pow(1 - vh, 5) / samples;
    }
    return sum;
}

// Rows by roughness, columns by `seen`, both in steps of their square root. Low half: edge, high half: whole, 65535 is 1.
using MirrorTable = std::array<uint32_t, kMirrorSteps * kMirrorSteps>;
inline constexpr MirrorTable kMirrorTable = {
#include "own_mirror_table.inc"
};

// It takes a million steps, too many for the first picture. So the finished table is above, and only its test computes it.
inline MirrorTable compute_mirror_table() {
    MirrorTable t = {};
    const auto at = [](int i, double least) { return std::max(least, std::pow(double(i) / (kMirrorSteps - 1), 2)); };
    const auto stored = [](double v) { return static_cast<uint32_t>(std::clamp(v, 0.0, 1.0) * 65535 + 0.5); };
    for (int y = 0; y < kMirrorSteps; ++y)
        for (int x = 0; x < kMirrorSteps; ++x) {
            const MirrorShare s = mirror_share(at(y, 0.03), at(x, 0.002));   // not quite 0, where the sum has nothing to add up
            t[y * kMirrorSteps + x] = stored(s.edge) | stored(s.whole) << 16;
        }
    return t;
}
}  // namespace nxrt::own
