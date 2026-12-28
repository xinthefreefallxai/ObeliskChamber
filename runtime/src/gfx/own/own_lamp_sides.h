// SPDX-License-Identifier: GPL-3.0-or-later
// Shadows of people in the light of single lamps: which way each map looks, and which places a shadow can reach. No Vulkan here, for the tests.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

#include "nxrt/own_characters.h"
#include "nxrt/own_light.h"

namespace nxrt::own {

// A map is as large as the game's, and one texel more on each side: a read at its edge then blends with the right neighbour.
inline constexpr uint32_t kLampInner = 512, kLampEdge = kLampInner + 2;

// Three rows, world to x, y and w, for one of the six sides around a lamp: +x, -x, +y, -y, +z, -z. x to the right, y down, w ahead. The axis after the
// main one goes to the right, turned round for the sides that look the other way, so that no side is a mirror's picture. As lamp_around in lamp_shadow.glsl.
inline void lamp_side(const float* place, uint32_t side, float* rows) {
    const uint32_t axis = side / 2;
    const float way = side % 2 ? -1.0f : 1.0f, inner = float(kLampInner) / kLampEdge;
    std::fill_n(rows, 12, 0.0f);
    rows[(axis + 1) % 3] = way * inner;
    rows[4 + (axis + 2) % 3] = inner;
    rows[8 + axis] = way;
    for (int i = 0; i < 3; ++i)
        for (int k = 0; k < 3; ++k) rows[4 * i + 3] -= rows[4 * i + k] * place[k];
}
// The same for a spot, from the rows x, y (up) and w that the game sees its map with.
inline void lamp_ahead(const float* view, float* rows) {
    const float inner = float(kLampInner) / kLampEdge;
    for (int k = 0; k < 4; ++k) {
        rows[k] = view[k] * inner;
        rows[4 + k] = -view[4 + k] * inner;
        rows[8 + k] = view[8 + k];
    }
}
// Whether l is the lamp that the game picked to throw shadows.
inline bool is_lamp(const LocalLight& l, const LampShadow& lamp) {
    return l.kind == (lamp.spot ? LocalKind::Spot : LocalKind::Point) && l.radius == lamp.reach && std::equal(l.position, l.position + 3, lamp.position);
}
// Whether the place's lamps lack a picked one. That is a lamp we did not read, and not one that lights nothing in this view.
inline bool lamp_lost(const std::vector<LocalLight>& all, const LampShadow& lamp) {
    return std::none_of(all.begin(), all.end(), [&](const LocalLight& l) { return is_lamp(l, lamp); });
}
// Whether the picture that such rows give is a mirror's.
inline bool lamp_mirrored(const float* r) {
    return r[0] * (r[5] * r[10] - r[6] * r[9]) - r[1] * (r[4] * r[10] - r[6] * r[8]) + r[2] * (r[4] * r[9] - r[5] * r[8]) < 0;
}

struct WorldBox {
    float low[3] = {1e30f, 1e30f, 1e30f}, high[3] = {-1e30f, -1e30f, -1e30f};
    bool any() const { return low[0] <= high[0]; }
    void add(const Bounds& b, const float* rows) {
        for (int axis = 0; axis < 3; ++axis) {
            const float* row = rows + 4 * axis;
            float at = row[3], reach = 0;
            for (int k = 0; k < 3; ++k) {
                at += row[k] * b.center[k];
                reach += std::abs(row[k]) * b.extent[k];
            }
            low[axis] = std::min(low[axis], at - reach);
            high[axis] = std::max(high[axis], at + reach);
        }
    }
    float distance2(const float* place) const {
        float sum = 0;
        for (int k = 0; k < 3; ++k) {
            const float d = std::max({low[k] - place[k], 0.0f, place[k] - high[k]});
            sum += d * d;
        }
        return sum;
    }
    float distance(const float* place) const { return std::sqrt(distance2(place)); }
};
// Around everything that the mesh can be bent to: a place on it is a mean of what its bones make of it. Not any(): not known.
inline WorldBox world_box(const CharacterMesh& m, const std::vector<Bone>& bones) {
    WorldBox box;
    if (m.bone_boxes.list && m.pose.influences) {
        for (const BoneBox& b : *m.bone_boxes.list) {
            if (b.bone >= m.pose.count) return {};
            box.add(b.bounds, &bones[m.pose.first + b.bone].row[0][0]);
        }
        return box;
    }
    if (m.bounds.extent[0] < 0) return box;
    for (uint32_t i = 0; i < m.pose.count; ++i) box.add(m.bounds, &bones[m.pose.first + i].row[0][0]);
    return box;
}
// Whether a box can be in the picture that these rows give.
inline bool lamp_sees(const float* rows, const WorldBox& box) {
    const auto most = [&](const float* a, float x, const float* b, float y) {   // of x a + y b in the box
        float v = a[3] * x + b[3] * y;
        for (int k = 0; k < 3; ++k) {
            const float n = a[k] * x + b[k] * y;
            v += n * (n > 0 ? box.high[k] : box.low[k]);
        }
        return v;
    };
    const float* w = rows + 8;
    if (most(w, 1, w, 0) < 0) return false;
    for (int j = 0; j < 8; j += 4)
        for (float way : {-1.0f, 1.0f})
            if (most(w, 1, rows + j, way) < 0) return false;
    return true;
}

// Whether anything in the picture can read this side of a point lamp's space: whether what the side holds, out to the lamp's reach, is in the view.
// filter: how far beside the way to a place its filter looks, as an angle. clip: four rows, world to x, y, z and w.
inline bool lamp_side_in_view(const float* place, float reach, uint32_t side, float filter, const float* clip) {
    const float least = 0.577f - filter;                            // the main axis of a way in the side's corner, and what the filter can take from it
    if (!(least > 0.2f)) return true;
    const float width = 1.001f + 2 * filter / least;
    const uint32_t axis = side / 2;
    float ends[5][3];
    for (int i = 0; i < 5; ++i) std::copy_n(place, 3, ends[i]);
    for (int i = 0; i < 4; ++i) {
        ends[i][axis] += side % 2 ? -reach : reach;
        ends[i][(axis + 1) % 3] += i & 1 ? reach * width : -reach * width;
        ends[i][(axis + 2) % 3] += i & 2 ? reach * width : -reach * width;
    }
    const auto beyond = [&](const float* row, float way, float room) {      // all of it lies outside one edge of the picture
        return std::ranges::all_of(ends, [&](const float* p) {
            const auto at = [&](const float* r) { return r[0] * p[0] + r[1] * p[1] + r[2] * p[2] + r[3]; };
            return way * at(row) > room * at(clip + 12) + 1e-3f * reach;
        });
    };
    for (const float way : {-1.0f, 1.0f})
        if (beyond(clip, way, 1.01f) || beyond(clip + 4, way, 1.01f)) return false;
    return !beyond(clip + 12, -1, 0);                               // behind the eye
}

// Where the shadows of one lamp can be: in its reach, no nearer to it than the first of those who stand near it, and in the cone that holds them.
struct LampCone {
    float place[3] = {}, reach = 0;
    float axis[3] = {}, cosine = -2;       // -2: every way
    float free = 0;                        // metres that are free in every direction
    float wide = 4;                        // the angle of cosine, and a little
    // filter: how far the edges' points lie from the way itself, as an angle. A spot's map can be stretched, so there every way counts.
    void set(const LampShadow& lamp, const std::vector<WorldBox>& boxes, float filter) {
        std::copy_n(lamp.position, 3, place);
        reach = lamp.reach;
        cosine = -2;
        wide = 4;
        free = boxes.empty() ? 0 : reach;
        float sum[3] = {};
        for (const auto& b : boxes) {
            if (!b.any()) { free = 0; return; }
            free = std::min(free, b.distance(place));
            float d[3], length = 0;
            for (int k = 0; k < 3; ++k) {
                d[k] = 0.5f * (b.low[k] + b.high[k]) - place[k];
                length += d[k] * d[k];
            }
            length = std::sqrt(length);
            for (int k = 0; k < 3; ++k) sum[k] += d[k] / std::max(length, 1e-6f);
        }
        const float length = std::sqrt(sum[0] * sum[0] + sum[1] * sum[1] + sum[2] * sum[2]);
        if (lamp.spot || !(free > 0) || !(length > 0.1f)) return;
        for (int k = 0; k < 3; ++k) axis[k] = sum[k] / length;
        float widest = 0;
        for (const auto& b : boxes)
            for (int corner = 0; corner < 8; ++corner) {      // the lamp is outside of the box, whose picture is then the hull of its corners'
                float along = 0, whole = 0;
                for (int k = 0; k < 3; ++k) {
                    const float d = (corner >> k & 1 ? b.high[k] : b.low[k]) - place[k];
                    along += d * axis[k];
                    whole += d * d;
                }
                widest = std::max(widest, std::acos(std::clamp(along / std::sqrt(whole), -1.0f, 1.0f)));
            }
        // A cone wider than half of everything does not hold the hull of its corners.
        if (widest + filter < 1.5f) {
            wide = widest + filter + 0.001f;
            cosine = std::cos(widest + filter);
        }
    }
    // Whether something in this box can have a part of a shadow on it. It may say so of one that is only close.
    bool touches(const WorldBox& box) const {
        if (box.distance2(place) > reach * reach) return false;
        float d[3], half[3], along = 0, most = 0, size = 0, whole = 0, last = 0;
        for (int k = 0; k < 3; ++k) {
            d[k] = 0.5f * (box.low[k] + box.high[k]) - place[k];
            half[k] = 0.5f * (box.high[k] - box.low[k]);
            along += d[k] * axis[k];
            most += half[k] * std::abs(axis[k]);
            whole += d[k] * d[k];
            size += half[k] * half[k];
            last += (std::abs(d[k]) + half[k]) * (std::abs(d[k]) + half[k]);
        }
        if (free > 0 && last < free * free) return false;                   // all of it is nearer than anybody
        if (cosine > 0 && along + most < 0) return false;           // all of it lies on the lamp's other side, like the ground under somebody who stands higher than the lamp
        whole = std::sqrt(whole);
        size = std::sqrt(size) + 0.002f;
        if (cosine < -1 || whole <= size) return true;
        return std::acos(std::clamp(along / whole, -1.0f, 1.0f)) - std::asin(size / whole) <= wide;
    }
};
struct LampReach {
    static constexpr uint32_t kMostCompared = 16384;
    std::vector<LampCone> lamps;
    WorldBox all;                          // around everything in the reach of any of them
    mutable uint32_t compared = 0;         // in this frame. Beyond the limit the answer is always yes, which is right too and costs the reads
    void clear() {
        lamps.clear();
        all = {};
        compared = 0;
    }
    void add(const LampCone& l) {
        lamps.push_back(l);
        for (int k = 0; k < 3; ++k) {
            all.low[k] = std::min(all.low[k], l.place[k] - l.reach);
            all.high[k] = std::max(all.high[k], l.place[k] + l.reach);
        }
    }
    // A thing with these bounds, placed by three rows.
    bool touches(const Bounds& b, const float* world) const {
        if (!(b.extent[0] >= 0 && b.extent[1] >= 0 && b.extent[2] >= 0)) return true;
        WorldBox box;
        box.add(b, world);
        for (int k = 0; k < 3; ++k)
            if (box.low[k] > all.high[k] || box.high[k] < all.low[k]) return false;
        for (const LampCone& l : lamps)
            if (++compared > kMostCompared || l.touches(box)) return true;
        return false;
    }
};
// How far from the way to a place the filter looks, as an angle: its points, and half a texel's blend on both sides.
inline float lamp_filter_angle(const LampFilter& f) { return std::asin(std::min(1.0f, 1.75f * (f.turned ? f.radius : 1.0f) / kLampInner)) + 0.0065f; }

}  // namespace nxrt::own
