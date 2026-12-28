// SPDX-License-Identifier: GPL-3.0-or-later
// Whether a sun map holds a box, and where a thing stands in one number. Every map of a picture asks this of everything that can throw a shadow.
#pragma once
#include <emmintrin.h>

#include <cmath>
#include <cstdint>
#include <cstring>

#include "nxrt/own_geometry.h"

namespace nxrt::own {

// The box on the two axes across the sun's light. Never left out for how far away it is along the light. clip: two rows, from the world to the map.
// All four columns of the world's rows are worked out at once, in the order of steps that one number at a time has: the answers are the same.
inline bool map_holds(const Bounds& b, const float (&world)[12], const float* clip) {
    static_assert(sizeof(Bounds) == 6 * sizeof(float));
    if (b.extent[0] < 0) return true;     // its size is not known
    const __m128 x = _mm_loadu_ps(world), y = _mm_loadu_ps(world + 4), z = _mm_loadu_ps(world + 8);
    const __m128 middle = _mm_loadu_ps(b.center), size = _mm_loadu_ps(b.center + 2);   // the last of the centre comes before the extent
    for (int axis = 0; axis < 2; ++axis, clip += 4) {
        const __m128 scale = _mm_add_ps(_mm_add_ps(_mm_mul_ps(_mm_set1_ps(clip[0]), x), _mm_mul_ps(_mm_set1_ps(clip[1]), y)), _mm_mul_ps(_mm_set1_ps(clip[2]), z));
        alignas(16) float s[4], c[4], r[4];
        _mm_store_ps(s, scale);
        _mm_store_ps(c, _mm_mul_ps(scale, middle));
        _mm_store_ps(r, _mm_mul_ps(_mm_andnot_ps(_mm_set1_ps(-0.0f), _mm_shuffle_ps(scale, scale, _MM_SHUFFLE(2, 1, 0, 3))), size));
        const float center = clip[3] + s[3] + c[0] + c[1] + c[2], radius = r[1] + r[2] + r[3];
        if (std::abs(center) > 1.01f + radius) return false;
    }
    return true;
}

// Where a thing stands, in one number.
inline uint64_t place_hash(const float (&world)[12]) {
    uint64_t w[6], a = 0x9e3779b97f4a7c15ull, b = 0xc2b2ae3d27d4eb4full;
    std::memcpy(w, world, sizeof w);
    const auto mix = [](uint64_t h, uint64_t v) { h ^= v; return (h << 29 | h >> 35) * 0xff51afd7ed558ccdull; };
    for (int i = 0; i < 6; i += 2) a = mix(a, w[i]), b = mix(b, w[i + 1]);   // two at a time: neither waits for the other
    return mix(a ^ a >> 32, b ^ b >> 29);
}

}  // namespace nxrt::own
