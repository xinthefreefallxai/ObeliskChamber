// SPDX-License-Identifier: GPL-3.0-or-later
// Light lost in corners and short shadows from the depth of this view. Distances in world units.
#pragma once
#include <cstdint>

namespace nxrt::own {

struct DarkSpot {
    float to_world[12] = {}, to_box[12] = {};   // rows, from and to the box centred at (0, -0.5, 0)
    float uv[4] = {1, 1, 0, 0};
    uint64_t picture = 0;
    float strength = 1;
    bool mirrored = false;
    bool operator==(const DarkSpot&) const = default;
};

// The scene seen in the two water mirrors. The room and place cubes fill every missing ray.
struct WaterReflection {
    uint32_t trace = 0, refine = 0, resolution = 0;
    float length = 0, bias = 0, normal = 0, power = 0;
    float intensity = 0, history = 0, speed = 0;
    bool jitter = false, fill = false, unseen = false, advanced = false;

    bool operator==(const WaterReflection&) const = default;
    bool enabled() const {
        return trace && intensity > 0;
    }
};

struct SurfaceSettings {
    struct Corners {
        float radius = 0, bias = 0, power = 1, strength = 0;
        float tint = 0, direct = 0;      // colour retained in shadow and share of direct light that can be lost
        bool operator==(const Corners&) const = default;
    } corners;
    struct Contact {
        float length = 0, thickness = 0, bias = 0, opacity = 0;
        float near_distance = 0, far_distance = 0, power = 1;
        uint32_t steps = 0;
        float min_angle = 0;             // degrees from the dominant axis of the receiver
        bool exclude_grass = false;
        bool operator==(const Contact&) const = default;
    } contact;
    struct Baked {
        uint64_t texture = 0;
        float uv[4] = {};
        float scale = 0, origin = 0, shift = 0, power = 0, minimum = 0;
        float rate[2] = {}, threshold[2] = {-1, -1};
        bool operator==(const Baked&) const = default;
    } baked;
    WaterReflection reflection;
    bool operator==(const SurfaceSettings&) const = default;
};

}  // namespace nxrt::own
