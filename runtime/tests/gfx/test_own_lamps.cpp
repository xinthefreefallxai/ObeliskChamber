// SPDX-License-Identifier: GPL-3.0-or-later
// Which places the shadows from a lamp can reach. What is left out by mistake would be a shadow with a straight edge, so that is what is looked for.
#include "own/own_lamp_sides.h"
#include "test_framework.h"

#include <random>
NXTEST_GROUP(gfx_own_lamps)

using namespace nxrt;

namespace {
struct Seen { float x, y, w; };
Seen seen(const float* rows, const float* p) {
    const auto dot = [&](int r) { return rows[r] * p[0] + rows[r + 1] * p[1] + rows[r + 2] * p[2] + rows[r + 3]; };
    return {dot(0), dot(4), dot(8)};
}
own::WorldBox placed(const own::Bounds& b, const float* world) {
    own::WorldBox box;
    box.add(b, world);
    return box;
}
// Whether the way from the lamp to p goes through a box.
bool through(const float* lamp, const float* p, const own::WorldBox& b) {
    float from = 0, to = 1;
    for (int k = 0; k < 3; ++k) {
        const float d = p[k] - lamp[k];
        if (std::abs(d) < 1e-9f) {
            if (lamp[k] < b.low[k] || lamp[k] > b.high[k]) return false;
            continue;
        }
        const float s = (b.low[k] - lamp[k]) / d, t = (b.high[k] - lamp[k]) / d;
        from = std::max(from, std::min(s, t));
        to = std::min(to, std::max(s, t));
    }
    return from <= to;
}
}  // namespace

NXTEST(lamp_sides) {
    std::mt19937 rng(5);
    std::uniform_real_distribution<float> any(-1, 1);
    const float lamp[3] = {3, -2, 7};
    float rows[6][12];
    for (uint32_t s = 0; s < 6; ++s) {
        own::lamp_side(lamp, s, rows[s]);
        CHECK(!own::lamp_mirrored(rows[s]));
    }
    for (int i = 0; i < 20000; ++i) {
        float d[3], p[3];
        for (int k = 0; k < 3; ++k) p[k] = lamp[k] + (d[k] = any(rng));
        int most = 0;
        for (int k = 1; k < 3; ++k) if (std::abs(d[k]) > std::abs(d[most])) most = k;
        const uint32_t side = 2 * most + (d[most] < 0);
        for (uint32_t s = 0; s < 6; ++s) {
            const auto v = seen(rows[s], p);
            // Without the texel around it each picture holds a sixth of all directions.
            const float edge = v.w * float(own::kLampInner) / own::kLampEdge;
            const float outside = std::max(std::abs(v.x), std::abs(v.y)) - edge;
            if (std::abs(outside) < 1e-4f || std::abs(v.w) < 1e-4f) continue;
            CHECK_EQ(v.w > 0 && outside < 0, s == side);
        }
    }
    const float ahead[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, -1, 2};
    own::lamp_ahead(ahead, rows[0]);
    CHECK(!own::lamp_mirrored(rows[0]));
    const float left[12] = {-1, 0, 0, 0, 0, 1, 0, 0, 0, 0, -1, 2};
    own::lamp_ahead(left, rows[0]);
    CHECK(own::lamp_mirrored(rows[0]));
}

NXTEST(lamp_reaches) {
    std::mt19937 rng(9);
    std::uniform_real_distribution<float> any(-1, 1), part(0, 1);
    const own::Bounds cube = {{0, 0, 0}, {0.5f, 0.5f, 0.5f}};
    const float filter = own::lamp_filter_angle({true, 16, 12});
    int hidden = 0, kept = 0, sides = 0, things = 0;
    for (int round = 0; round < 3000; ++round) {
        own::LampShadow lamp;
        for (float& v : lamp.position) v = 5 * any(rng);
        lamp.reach = 4;
        std::vector<own::WorldBox> boxes(1 + round % 3);
        for (auto& b : boxes) {
            const float world[12] = {0.7f, 0, 0, lamp.position[0] + 2.5f * any(rng), 0, 1.9f, 0, lamp.position[1] + 2.5f * any(rng), 0, 0, 0.5f, lamp.position[2] + 2.5f * any(rng)};
            b.add(cube, world);
        }
        own::LampCone cone;
        cone.set(lamp, boxes, filter);
        float rows[6][12];
        for (uint32_t s = 0; s < 6; ++s) own::lamp_side(lamp.position, s, rows[s]);
        const float size = 0.2f + 2 * part(rng);
        const float world[12] = {size, 0, 0, lamp.position[0] + 4 * any(rng), 0, size, 0, lamp.position[1] + 4 * any(rng), 0, 0, size, lamp.position[2] + 4 * any(rng)};
        const bool touched = cone.touches(placed(cube, world));
        ++things;
        kept += touched;
        for (int i = 0; i < 40; ++i) {
            float p[3], far = 0;
            for (int k = 0; k < 3; ++k) {
                p[k] = world[4 * k + 3] + 0.5f * size * (i < 16 ? i >> k & 1 ? 1.0f : -1.0f : any(rng));     // also its corners
                far += (p[k] - lamp.position[k]) * (p[k] - lamp.position[k]);
            }
            far = std::sqrt(far);
            if (far > lamp.reach) continue;
            // One of the filter's points, beside the way to p.
            float q[3], length = 0;
            for (int k = 0; k < 3; ++k) {
                q[k] = (p[k] - lamp.position[k]) / far + 0.57f * filter * any(rng);
                length += q[k] * q[k];
            }
            for (int k = 0; k < 3; ++k) q[k] = lamp.position[k] + q[k] * far / std::sqrt(length);
            for (const auto& b : boxes) {
                if (!through(lamp.position, q, b)) continue;
                ++hidden;
                CHECK(touched);
                // The two ways out in the shader.
                float along = 0;
                for (int k = 0; k < 3; ++k) along += (p[k] - lamp.position[k]) * cone.axis[k];
                CHECK(far >= cone.free - 1e-3f && along >= cone.cosine * far - 1e-3f);
                // The side of the space that q lies in has b in its picture.
                for (uint32_t s = 0; s < 6; ++s) {
                    const auto v = seen(rows[s], q);
                    if (v.w > 0 && std::abs(v.x) < v.w && std::abs(v.y) < v.w) CHECK(own::lamp_sees(rows[s], b));
                }
            }
        }
        for (uint32_t s = 0; s < 6; ++s) sides += own::lamp_sees(rows[s], boxes[0]);
    }
    std::printf("    %d places behind somebody; %d of %d things are looked at, %.2f sides a person\n", hidden, kept, things, sides / 3000.0);
    CHECK(hidden > 3000);
    CHECK(kept < things * 3 / 4);
    CHECK(sides < 3000 * 4);
}

NXTEST(lamp_reach_unknown) {
    own::LampShadow lamp{{0, 0, 0}, 10, false};
    own::LampCone cone;
    const own::Bounds cube = {{0, 0, 0}, {0.5f, 0.5f, 0.5f}};
    const auto at = [&](float x, float y) {
        const float world[12] = {1, 0, 0, x, 0, 1, 0, y, 0, 0, 1, 0};
        return cone.touches(placed(cube, world));
    };
    own::WorldBox near;
    near.low[0] = 2; near.high[0] = 3;
    near.low[1] = near.low[2] = -0.5f; near.high[1] = near.high[2] = 0.5f;
    cone.set(lamp, {near}, 0.02f);
    CHECK_EQ(cone.free, 2.0f);
    CHECK(at(5, 0));
    CHECK(!at(-5, 0) && !at(5, 5) && !at(1, 0) && !at(12, 0));
    cone.set(lamp, {near, own::WorldBox{}}, 0.02f);     // one whose place is not known: everywhere in reach
    CHECK(at(-5, 0) && at(1, 0) && !at(12, 0));
    near.low[0] = -1;                                    // around the lamp itself
    cone.set(lamp, {near}, 0.02f);
    CHECK(at(-5, 0) && at(1, 0) && !at(12, 0));
    lamp.spot = true;
    near.low[0] = 2;
    cone.set(lamp, {near}, 0.02f);
    CHECK(at(-5, 0) && !at(1, 0));
}

namespace {
struct Turned { float axis[3][3]; };
template<class Rng> Turned turned(Rng& rng) {
    std::normal_distribution<float> any;
    Turned t{};
    for (int i = 0; i < 3; ++i) {
        for (float& v : t.axis[i]) v = any(rng);
        for (int j = 0; j < i; ++j) {
            float along = 0;
            for (int k = 0; k < 3; ++k) along += t.axis[i][k] * t.axis[j][k];
            for (int k = 0; k < 3; ++k) t.axis[i][k] -= along * t.axis[j][k];
        }
        const float length = std::hypot(t.axis[i][0], t.axis[i][1], t.axis[i][2]);
        for (float& v : t.axis[i]) v /= length;
    }
    return t;
}
}  // namespace

// Each side of a lamp's space that the filter of a pixel can look into is one that counts as in the view.
NXTEST(lamp_sides_in_view) {
    std::mt19937 rng(21);
    std::uniform_real_distribution<float> any(-1, 1), part(0, 1);
    int read = 0, kept = 0, sides = 0;
    for (int round = 0; round < 4000; ++round) {
        const float filter = own::lamp_filter_angle({round % 2 != 0, 16, 2 + 10 * part(rng)});
        const Turned eye = turned(rng);
        const float at[3] = {any(rng), any(rng), any(rng)}, wide = 0.3f + part(rng), high = wide * 9 / 16, reach = 1 + 9 * part(rng);
        float clip[16] = {}, lamp[3];
        for (int k = 0; k < 3; ++k) {
            lamp[k] = at[k] + 12 * any(rng);
            clip[k] = eye.axis[0][k] / wide;
            clip[4 + k] = eye.axis[1][k] / high;
            clip[12 + k] = eye.axis[2][k];
        }
        for (int r : {0, 4, 12})
            for (int k = 0; k < 3; ++k) clip[r + 3] -= clip[r + k] * at[k];
        clip[11] = 0.1f;
        bool in[6];
        for (uint32_t s = 0; s < 6; ++s) kept += in[s] = own::lamp_side_in_view(lamp, reach, s, filter, clip);
        sides += 6;
        for (int i = 0; i < 300; ++i) {
            const float w = 14 * part(rng), x = any(rng) * wide * w, y = any(rng) * high * w;
            float d[3], far = 0;
            for (int k = 0; k < 3; ++k) {
                d[k] = at[k] + x * eye.axis[0][k] + y * eye.axis[1][k] + w * eye.axis[2][k] - lamp[k];
                far += d[k] * d[k];
            }
            far = std::sqrt(far);
            if (far > reach || far < 1e-3f) continue;
            int most = 0;
            for (int k = 0; k < 3; ++k) d[k] = d[k] / far + 0.57f * filter * any(rng);
            for (int k = 1; k < 3; ++k) if (std::abs(d[k]) > std::abs(d[most])) most = k;
            ++read;
            CHECK(in[2 * most + (d[most] < 0)]);
        }
    }
    std::printf("    %d places in the view, %d of %d sides are drawn\n", read, kept, sides);
    CHECK(read > 20000);
    CHECK(kept < sides * 6 / 10);
    const float clip[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0.1f, 0, 0, -1, 0}, behind[3] = {0, 0, 5};
    for (uint32_t s = 0; s < 6; ++s) {
        CHECK_EQ(own::lamp_side_in_view(behind, 4, s, 0.02f, clip), false);        // no nearer to the eye than one metre behind it
        CHECK(own::lamp_side_in_view(behind, 4, s, 0.5f, clip));                   // a filter that looks everywhere
    }
}

// All lamps together say what any of them says, until too many were asked.
NXTEST(lamp_reach_together) {
    std::mt19937 rng(4);
    std::uniform_real_distribution<float> any(-1, 1), part(0, 1);
    own::LampReach reach;
    const own::Bounds cube = {{0, 0, 0}, {0.5f, 0.5f, 0.5f}};
    const float middle[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
    CHECK(!reach.touches(cube, middle));
    int yes = 0;
    uint32_t compared = 0;
    for (int round = 0; round < 200; ++round) {
        reach.clear();
        for (int i = 0; i <= round % 4; ++i) {
            const own::LampShadow lamp{{4 * any(rng), 4 * any(rng), 4 * any(rng)}, 2 + 3 * part(rng), false};
            own::WorldBox b;
            for (int k = 0; k < 3; ++k) {
                b.low[k] = lamp.position[k] + 1.5f * any(rng);
                b.high[k] = b.low[k] + part(rng);
            }
            own::LampCone cone;
            cone.set(lamp, {b}, 0.03f);
            reach.add(cone);
        }
        for (int i = 0; i < 80; ++i) {
            const Turned t = turned(rng);
            const float size = 0.1f + 2 * part(rng);
            float world[12];
            for (int k = 0; k < 3; ++k) {
                for (int j = 0; j < 3; ++j) world[4 * k + j] = size * t.axis[j][k];
                world[4 * k + 3] = 6 * any(rng);
            }
            const auto box = placed(cube, world);
            const bool one = std::ranges::any_of(reach.lamps, [&](const own::LampCone& l) { return l.touches(box); });
            CHECK_EQ(reach.touches(cube, world), one);
            yes += one;
        }
        compared += reach.compared;
    }
    std::printf("    %d of 16000 things are near a shadow, %u times a lamp was asked\n", yes, compared);
    CHECK(compared > 1000 && compared < 16000 * 2);
    CHECK(yes > 500 && yes < 8000);
    CHECK(reach.touches({}, middle));                           // nobody knows where that is
    reach.clear();
    own::LampCone cone;
    own::WorldBox near;
    std::fill_n(near.low, 3, 1.0f);
    std::fill_n(near.high, 3, 1.5f);
    cone.set({{0, 0, 0}, 5, false}, {near}, 0.02f);
    reach.add(cone);
    CHECK(!reach.touches(cube, middle));
    reach.compared = own::LampReach::kMostCompared;
    CHECK(reach.touches(cube, middle));
    const float away[12] = {1, 0, 0, 90, 0, 1, 0, 0, 0, 0, 1, 0};
    CHECK(!reach.touches(cube, away));
}

// A picked lamp that we did not read costs a shadow and is worth a line in the log. One that is only out of view is not.
NXTEST(lamp_not_read) {
    own::LampShadow lamp;
    lamp.reach = 4;
    lamp.spot = false;
    const float place[3] = {-5.133f, 15.901f, -24.487f};
    std::copy_n(place, 3, lamp.position);
    std::vector<own::LocalLight> all(3);
    for (auto& l : all) {
        l.kind = own::LocalKind::Point;
        l.radius = 4;
        std::copy_n(place, 3, l.position);
    }
    CHECK(!own::lamp_lost(all, lamp));
    all[0].kind = own::LocalKind::Spot;      // each differs in one thing
    all[1].radius = 4.5f;
    all[2].position[2] = 24.487f;
    CHECK(own::lamp_lost(all, lamp));
    CHECK(own::lamp_lost({}, lamp));
    lamp.spot = true;
    CHECK(!own::lamp_lost(all, lamp));
}
