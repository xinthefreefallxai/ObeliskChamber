// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "own_mark_bins.h"
#include "nxrt/own_projection.h"
#include "nxrt/own_geometry.h"
#include "nxrt/own_particles.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace nxrt::own {
// The projected shape's local coordinates run from -1 to 1 along each half axis.
// Only the order of the boxes in this vector counts for drawing order.
struct GroundMark {
    float local[12];                 // world to box, including offset
    float colour[4], second[4];       // particle colours and alphas before the combiner
    float glow[4];                    // emission in the two units, w = slope cutoff
    float normal, relief, steps[2];
    uint32_t image, bump, height, options;
    uint32_t colour_input[2], alpha_input[2];
    uint32_t join, mesh, pictures;
    float fade = 1.0f;
};
static_assert(sizeof(GroundMark) == 10 * 16);

struct MarkBox {
    float centre[3], axes[3][3];

    bool set(GroundMark& mark, const float* place, const float span[3][3], const float* pivot) {
        for (unsigned j = 0; j < 3; ++j) {
            for (unsigned i = 0; i < 3; ++i) axes[i][j] = span[i][j] * 0.5f;
            centre[j] = place[j] + axes[0][j] * pivot[0] + axes[1][j] * pivot[1];
        }
        bool mirrored;
        if (!box_coordinates(centre, axes[0], axes[1], axes[2], mark.local, mirrored)) return false;
        return true;
    }
};

struct MarkBuffer {
    struct Entry {
        GroundMark box;
        MarkBins::Range tiles;
        float order = 0;
        uint32_t index = 0;
    };
    std::vector<Entry> visible;
    uint64_t excess = 0;
    float low[3] = {}, high[3] = {};      // around the boxes given to `surround`
    mutable uint32_t compared = 0;        // pairs of a thing and a box looked at in this view
    // A guess, for the main thread: beyond it a thing counts as marked, which costs the card more but is never wrong.
    static constexpr uint32_t kMostCompared = 16384;
    void clear() {
        visible.clear();
        excess = 0;
        compared = 0;
        std::fill_n(low, 3, 1e30f);
        std::fill_n(high, 3, -1e30f);
    }
    void surround(const MarkBox& box) {
        for (int k = 0; k < 3; ++k) {
            const float reach = std::abs(box.axes[0][k]) + std::abs(box.axes[1][k]) + std::abs(box.axes[2][k]);
            low[k] = std::min(low[k], box.centre[k] - reach);
            high[k] = std::max(high[k], box.centre[k] + reach);
        }
    }
    // Whether a mark can lie on a thing with these bounds, placed by three rows. It may say so of one that is only close:
    // of the axes that could part the two boxes it tries the world's and the mark's.
    bool touches(const Bounds& b, const float* world) const {
        if (!(b.extent[0] >= 0 && b.extent[1] >= 0 && b.extent[2] >= 0)) return true;   // unknown
        for (int axis = 0; axis < 3; ++axis) {
            const float* row = world + 4 * axis;
            float at = row[3], reach = 0.002f;                                         // a little more than rounding
            for (int k = 0; k < 3; ++k) {
                at += row[k] * b.center[k];
                reach += std::abs(row[k]) * b.extent[k];
            }
            if (at + reach < low[axis] || at - reach > high[axis]) return false;
        }
        for (const Entry& mark : visible) {
            if (++compared > kMostCompared) return true;
            int axis = 0;
            for (; axis < 3; ++axis) {
                const float* row = mark.box.local + 4 * axis;
                float at = row[3], reach = 1.002f;                                     // the box runs from -1 to 1
                for (int k = 0; k < 4; ++k) {
                    const float v = row[0] * world[k] + row[1] * world[4 + k] + row[2] * world[8 + k];
                    if (k == 3) at += v;
                    else {
                        at += v * b.center[k];
                        reach += std::abs(v) * b.extent[k];
                    }
                }
                if (std::abs(at) > reach) break;
            }
            if (axis == 3) return true;
        }
        return false;
    }
    void add(const GroundMark& box, MarkBins::Range tiles, float order = 0, uint32_t index = 0) {
        if (tiles.empty()) return;
        visible.push_back({box, tiles, order, index});
    }
    void add_particle(const GroundMark& box, MarkBins::Range tiles, const ParticleKind& kind, float born, float ahead, uint32_t i) {
        const float key = kind.order == ParticleOrder::NewestFirst ? -born : kind.order == ParticleOrder::OldestFirst ? born :
                          kind.writes_depth ? ahead : -ahead;
        add(box, tiles, key, i);
    }
    void finish_emitter(size_t first, ParticleOrder order) {
        if (order != ParticleOrder::AsTheyAre)
            std::sort(visible.begin() + first, visible.end(), [](const auto& a, const auto& b) {
                return a.order != b.order ? a.order < b.order : a.index < b.index;
            });
        // Trim only complete emitters' sorted output. Leave room to append another
        // group without moving the retained boxes after every single particle.
        if (visible.size() >= 2 * MarkBins::kLimit) keep_last();
    }
    void keep_last() {
        if (visible.size() <= MarkBins::kLimit) return;
        excess += visible.size() - MarkBins::kLimit;
        visible.erase(visible.begin(), visible.end() - MarkBins::kLimit);
    }
    // The first four words always exist. With no boxes a neutral descriptor suffices.
    uint64_t bytes(const MarkBins& grid) const {
        return sizeof(MarkBins) + grid.count * sizeof(GroundMark) + grid.size() * sizeof(uint32_t);
    }
    bool write(const MarkBins& grid, std::span<uint32_t> data) const {
        if (grid.count != visible.size() || bytes(grid) > data.size_bytes()) return false;
        std::memcpy(data.data(), &grid, sizeof grid);
        auto* base = data.data() + sizeof grid / sizeof(uint32_t);
        auto words = data.subspan((sizeof grid + grid.count * sizeof(GroundMark)) / sizeof(uint32_t));
        std::fill_n(words.begin(), static_cast<size_t>(grid.size()), 0u);
        for (uint32_t i = 0; i < grid.count; ++i) {
            std::memcpy(base + i * (sizeof(GroundMark) / sizeof(uint32_t)), &visible[i].box, sizeof(GroundMark));
            grid.add(words, visible[i].tiles, i);
        }
        return true;
    }
};
} // namespace nxrt::own
