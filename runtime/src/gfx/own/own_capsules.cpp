// SPDX-License-Identifier: GPL-3.0-or-later
// Our own renderer's contact shadows. Bin the world bounds in the same coordinates as the local lights.
#include "nxrt/own_capsules.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace nxrt::own {

uint32_t bin_capsules(const float* clip, float y_sign, const std::vector<Capsule>& capsules, CapsuleGrid& grid) {
    if (capsules.empty()) return 0;
    // Work in cached memory. The destination may be mapped write-combined memory.
    decltype(grid.mask) mask{};
    decltype(grid.words) words{};
    uint32_t count = 0;
    for (const auto& c : capsules) {
        if (count == kMaxCapsules) break;
        const auto project = [&](const float* r) {
            return r[0] * c.center[0] + r[1] * c.center[1] + r[2] * c.center[2] + r[3];
        };
        const auto radius = [&](const float* r) {
            return std::abs(r[0]) * c.reach[0] + std::abs(r[1]) * c.reach[1] + std::abs(r[2]) * c.reach[2];
        };
        const float depth = project(clip + 12), extent = radius(clip + 12);
        const float front = depth - extent, back = depth + extent;
        if (!(back > 0) || !std::isfinite(back) || !std::isfinite(front)) continue;
        int low[3], high[3];
        const auto axis = [&](int j, int size, float sign) {
            const auto* r = clip + j * 4;
            const float mid = sign * project(r), d = radius(r);
            if (!std::isfinite(mid) || !std::isfinite(d)) return false;
            // Divide each end by whichever W takes it farther from the other.
            const float near_w = std::max(front, 1e-8f);
            const float a = (mid - d) / (mid < d ? near_w : back);
            const float b = (mid + d) / (mid > -d ? near_w : back);
            if (a > 1 || b < -1) return false;
            const auto tile = [&](float x) { return std::min(size - 1, int((std::clamp(x, -1.0f, 1.0f) + 1) * (0.5f * size))); };
            low[j] = tile(a);
            high[j] = tile(b);
            return true;
        };
        if (!axis(0, 32, 1) || !axis(1, 18, y_sign)) continue;
        low[2] = int(std::clamp(front * 0.5f, 0.0f, 31.0f));
        high[2] = int(std::min(back * 0.5f, 31.0f));
        constexpr int offset[] = {0, 32, 50};
        const uint32_t word = count / 32;
        for (int j = 0; j < 3; ++j) {
            for (int i = offset[j] + low[j]; i <= offset[j] + high[j]; ++i) {
                mask[i][word] |= 1u << (count % 32);
                words[i] |= 1u << word;
            }
        }
        grid.records[count++] = c;
    }
    if (count) {
        std::memcpy(grid.mask, mask, sizeof mask);
        std::memcpy(grid.words, words, sizeof words);
    }
    return count;
}

}  // namespace nxrt::own
