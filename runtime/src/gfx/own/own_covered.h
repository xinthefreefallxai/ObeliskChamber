// How a picture is taken with fewer points, each the mean of the pixels it covers (shaders/covered.glsl): the reads to a point in one direction, and how wide
// one is. A read between two pixels holds two and no more. One of 1 + 1/m pixels (4/3, 1.5, 2) never touches a third, and nor does one of a pixel or less.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace nxrt::own {

struct Reads {
    int32_t count = 1;
    float part = 1;   // pixels to a read
};

// from, to: pixels and points across the picture. off: how many pixels its far edge may be off for fewer reads, as a number of points is rounded.
inline Reads reads_of(uint32_t from, uint32_t to, double off = 1) {
    if (!from || !to) return {};
    for (int32_t n = 1;; ++n) {
        const double reads = static_cast<double>(to) * n, part = from / reads;
        if (part <= 1) return {n, static_cast<float>(part)};
        const double even = 1 + 1 / std::max(std::round(1 / (part - 1)), 1.0);
        if (std::abs(even - part) * reads <= off) return {n, static_cast<float>(even)};
    }
}

}   // namespace nxrt::own
