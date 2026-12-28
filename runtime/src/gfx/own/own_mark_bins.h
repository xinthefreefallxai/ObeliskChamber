// SPDX-License-Identifier: GPL-3.0-or-later
// Lists of projected particle marks in drawing order. Each non-empty tile starts with a mask
// of occupied words. A word has one bit per mark, so reading from the bottom bit reproduces
// emitter order even when boxes were inserted in a different order.
#pragma once
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <span>

namespace nxrt::own {
struct MarkBins {
    // Guesses for the memory and pixel cost. At 4K, 128 marks need 160 KiB of tile storage.
    static constexpr uint32_t kTile = 32, kLimit = 32 * 32;
    uint32_t columns = 0, rows = 0, stride = 0, count = 0;

    explicit MarkBins(uint32_t width, uint32_t height, uint32_t requested) {
        if (!width || !height || !requested) return;
        count = std::min(requested, kLimit);
        columns = 1 + (width - 1) / kTile;
        rows = 1 + (height - 1) / kTile;
        stride = 2 + (count - 1) / 32;
    }
    uint64_t size() const { return uint64_t{columns} * rows * stride; }   // 32-bit words
    struct Range {
        uint32_t x0, y0, x1, y1;   // half-open, in tiles
        bool empty() const { return x0 == x1 || y0 == y1; }
    };

    // Matrix rows giving clip x, y and w. Transform all eight corners. If the eye plane
    // intersects the box, keep every visible tile. The pixel shader still checks its volume.
    Range bounds(const float* clip, const float* screen, float y_sign, uint32_t visible,
                 const float* center, const float axes[3][3]) const {
        float low[2] = {float(visible), screen[1]}, high[2] = {};
        // A box crossing the eye can still lie wholly outside one clip plane.
        // Reject it before falling back to a full set of tiles.
        unsigned behind = 0, outside = 63;
        const float right = 2.0f * float(visible) / screen[0] - 1.0f;
        for (int corner = 0; corner < 8; ++corner) {
            float p[3];
            for (int c = 0; c < 3; ++c)
                p[c] = center[c] + (corner & 1 ? axes[0][c] : -axes[0][c]) +
                       (corner & 2 ? axes[1][c] : -axes[1][c]) + (corner & 4 ? axes[2][c] : -axes[2][c]);
            const auto row = [&](int i) { return clip[i] * p[0] + clip[i + 1] * p[1] + clip[i + 2] * p[2] + clip[i + 3]; };
            const float w = row(12);
            const float xy[] = {row(0), row(4) * y_sign};
            const float z = row(8);
            outside &= (xy[0] < -w ? 1u : 0u) | (xy[0] > right * w ? 2u : 0u) |
                       (xy[1] < -w ? 4u : 0u) | (xy[1] > w ? 8u : 0u) | (z < 0 ? 16u : 0u) | (z > w ? 32u : 0u);
            if (!(w > 0)) {
                ++behind;
                continue;
            }
            for (int i = 0; i < 2; ++i) {
                const float v = (xy[i] / w + 1.0f) * (screen[i] * 0.5f);
                low[i] = std::min(low[i], v);
                high[i] = std::max(high[i], v);
            }
        }
        if (outside || behind == 8) return {};
        if (behind) return {0, 0, columns, rows};
        const auto tile = [](float x, float limit, bool end) {
            const float v = std::clamp(x, 0.0f, limit) / kTile;
            return static_cast<uint32_t>(end ? std::ceil(v) : v);
        };
        // Clip before rounding to tiles. A partially visible last tile does not extend the view.
        if (low[0] >= std::min(high[0], float(visible)) || low[1] >= std::min(high[1], screen[1])) return {};
        return {tile(low[0], float(visible), false), tile(low[1], screen[1], false),
                tile(high[0], float(visible), true), tile(high[1], screen[1], true)};
    }
    void add(std::span<uint32_t> words, Range range, uint32_t i) const {
        if (i >= count || range.x1 > columns || range.y1 > rows || words.size() < size()) return;
        for (uint32_t y = range.y0; y < range.y1; ++y)
            for (uint32_t x = range.x0; x < range.x1; ++x) {
                const auto t = (uint64_t{y} * columns + x) * stride;
                words[t] |= 1u << (i / 32);
                words[t + 1 + i / 32] |= 1u << (i & 31);
            }
    }
};
static_assert(sizeof(MarkBins) == 16);
}  // namespace nxrt::own
