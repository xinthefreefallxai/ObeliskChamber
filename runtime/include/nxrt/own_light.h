// SPDX-License-Identifier: GPL-3.0-or-later
// Our own renderer's light: direct and hemispherical irradiance before exposure, in linear RGB.
#pragma once
#include <array>
#include <cstdint>
#include <memory>
#include <vector>

#include "nxrt/own_light_cubes.h"
#include "nxrt/own_surroundings.h"

namespace nxrt::own {

// Converts the two ambient radiance rows to the same irradiance units as direct light.
inline constexpr float kDomePi = 3.14159265f;

// A point light has a constant cone factor of one. Spot directions point away from the lamp.
inline constexpr uint32_t kMaxLocalLights = 256;
enum class LocalKind : uint32_t { Point = 1, Spot, Rectangle, Box };
struct LocalLight {
    float position[3] = {}, radius = 0;
    float color[3] = {}, distance_scale = 1;
    float direction[3] = {}, distance_bias = 1;
    float cone_scale = 0, cone_offset = 1, relative = 0;
    LocalKind kind = LocalKind::Point;
    float right[3] = {}, half_width = 0;    // rectangle's tangent axis and half dimensions
    float edge[3] = {}, half_height = 0;    // fraction of the box to feather on each axis
    float box[12] = {};                     // world to local rows
    float gains[4] = {1, 1, 1, 1};          // how much of it the world gets and people, then of the world's share the soft light and the highlight
    bool operator==(const LocalLight&) const = default;
};

// Both of the game's loaded dome lookups use these six square faces.
// Two independent weights for the upper and lower light, in RG8.
struct Dome {
    static constexpr uint32_t edge = 16;
    std::array<uint8_t, 6 * edge * edge * 2> rg{};
};
// Land that lies in a light of its own, on the map of the world: from one side, with one colour and one brightness, whatever the hour. A picture with
// four channels says where: a point has as much of it as the darkest channel is dark, each by its strength.
struct LandLight {
    uint64_t mask = 0;                   // tagged texture handle, 0: there is no such land
    float scale[2] = {}, shift[2] = {};  // of the picture: (x and z plus shift) times scale
    float strength[4] = {};
    float way[3] = {};                   // towards the light, unit length
    float color[3] = {}, around[3] = {}; // in scene primaries, `around` as radiance
    float stops = 0;                     // the exposure that they are meant for
    float tint[3] = {1, 1, 1}, tint_width = 1, tint_strength = 0;   // of its shade
    bool operator==(const LandLight&) const = default;
};
struct Light {
    float sun_direction[3] = {0.452f, 0.803f, 0.402f};   // towards the sun, unit length
    float sun_color[3] = {1.05f, 0.98f, 0.86f};
    float sky_color[3] = {0.34f, 0.40f, 0.50f};
    float ground_color[3] = {0.16f, 0.14f, 0.12f};
    float exposure = 1.0f;
    // How much of the sun comes through what is thin (Material::through): a share that is largest where the surface looks away from the sun, the
    // power of that change, a share that is always there, what a shadow leaves of it at least, and how far the light bends towards the normal.
    float through_turned = 0, through_power = 1, through_always = 0, through_shade = 1, through_bend = 1;
    float sun_mirror = 0.25f;            // share of the sun's light in what smooth surfaces mirror of it
    uint64_t irradiance = 0;             // tagged texture handle for the scene's diffuse cube
    bool environment = false;            // when the probe is unavailable, integrate the view's sky instead
    float open_sky = 0.5f, diffuse_albedo = 0.18f;  // fallback only: sky visibility and average ground reflectance
    uint64_t cloud_mask[2] = {};
    float wind[2] = {}, cloud_rotation[2] = {};   // (cos, sin) pairs
    float cloud_period[2] = {}, cloud_offset = 0, cloud_inverse_size = 0;
    float cloud_amount = 0, cloud_start = 0, cloud_inverse_range = 0, cloud_power = 1;
    float shadow_tint[3] = {};           // near and distant hues in scene primaries, including their intensities
    float distant_tint[3] = {};
    float shadow_gain = 1, distant_gain = 1;   // rates interpolate separately from the scaled hues
    float shade_area = 1.0f;             // cosine at the end of the terminator
    float shade_start = 0, shade_inverse_range = 0, shade_power = 1;

    // Half widths in world units. Both maps follow the camera with a margin for reuse.
    float shadow_radius[2] = {14.0f, 68.0f};
    float shadow_depth = 160.0f;          // half depth, including casters above the view
    float shadow_normal_bias = 1.4f;      // texels
    float shadow_depth_bias = 0.65f;      // texels towards the light
    float shadow_filter_radius = 0.75f;   // texels, on top of the bilinear comparison
    float shadow_strength = 1.0f;
    std::vector<LocalLight> local;
    std::shared_ptr<const Dome> dome;
    float up_weights[2] = {1, 0};        // the dome lookup at +Y, for light metering
    Surroundings surroundings;
    std::shared_ptr<const LightCubes> cubes;   // what to make the surroundings' cubes from. Null: the game's are taken
    LandLight land;
    bool operator==(const Light&) const = default;
};

}  // namespace nxrt::own
