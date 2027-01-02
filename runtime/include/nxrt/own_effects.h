// SPDX-License-Identifier: GPL-3.0-or-later
// Our own renderer's sky, fog and the final picture's settings, as plain data (own_scene.h). Each value has a default that gives a good
// picture, so a reader fills in what it can read. Colours are linear, in the primaries the scene's colours are in (own_color.h).
#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <vector>

#include "nxrt/own_particles.h"

namespace nxrt::own {

// What the scene is multiplied with at exposure value 0 (before `offset`, and for light in the game's units): middle grey, and eight for the
// three stops that lie between a value and its light.
inline constexpr float kExposureAtZero = 0.18f * 8;
// The light of Material::glow 1 with `glow_as_shown`, times the exposure: middle grey. The game gives such a glow 2^(EV100 - 3) / 100 of its own units of
// light, and its EV100 is the exposure value above plus log2(100), so the hundred is not seen.
inline constexpr float kGlowShown = kExposureAtZero / 8;

// How bright the scene is shown. This is the only exposure of the picture: the scene is drawn in the light's units (own_sky.h, light_scale).
// The automatic one goes by the light on level ground, as the game does, or without that by the picture: it brings its mean to a fixed level.
struct Exposure {
    bool automatic = true;                // else the scene is multiplied with `fixed`
    float fixed = 1.0f;
    bool by_light = false;                // go by the light, when it was read from the game
    std::vector<float> lift;              // by the light only: stops brighter than that, in even steps of the ground's EV100. Empty: none
    float lift_from = -11.64386f, lift_to = 13.75614f;   // EV100 at the ends of it
    float target = 0.42f;                 // by the picture: what its mean becomes. Grey ground in the open (0.18 in the game) is that much darker outdoors
    float offset = 0.0f;                  // stops, darker above 0
    float slope = 1.0f, bias = 0.0f;      // applied to the measured EV100 first, in the game's units of light, as the limits. Slope 0: bias is the EV
    float min_ev = -11.6f, max_ev = 13.4f;
    float low = 0.1f, high = 0.9f;        // the part of the picture that counts, by brightness: the darkest and the brightest tenth do not
    // A one-metre square at the target. The alternate probe (view +113)
    // is for a fixed position. Then +116 is the exact sun share, otherwise a minimum.
    bool spot = false;
    float position[3] = {}, visibility_floor = 1;
    float indoors = 0.5f;                 // spot meter's room weights, both kinds at the midpoint
    bool missing_zone = false, alternate_probe = false;
    uint32_t mode = 0;
    float brighter_speed = 0.4f, darker_speed = 0.8f;   // of the eye's getting used to a new brightness, 1/s
    float step = -1.0f;                   // seconds that the game's clock went on by with this picture: none while it stands still. Below 0: not known, by our own clock
    double clock = -1;                    // the sum of `step` over all pictures of this view so far, also those that were never drawn. Below 0: not known, and `step` alone counts
    uint32_t starts = 0;                  // another number than in the last frame: the eye is used to the new brightness at once
    // How much is left of the distance from the middle of the exposure where the neighbourhood is brighter than that: windows of a dark room keep
    // their drawing. 1: all of it, and nothing is worked out.
    float bright_contrast = 1.0f;
    // People have an exposure of their own from the same measure, so that they stay readable where the place is dark. Off: the place's.
    struct People {
        bool on = false;
        std::vector<float> lift;          // as above
        float offset = 0.0f, slope = 1.0f, bias = 0.0f, min_ev = -11.6f, max_ev = 13.4f;
        bool operator==(const People&) const = default;
    } people;
    bool operator==(const Exposure&) const = default;
};

// Light that spreads around what is brighter than a threshold.
struct Bloom {
    float strength = 0.125f;              // 0: none
    float threshold = 1.0f;               // in units of ToneCurve::white
    float knee = 0.25f;                   // softness of the threshold, a share of it
    bool operator==(const Bloom&) const = default;
};

// A soft veil of the picture's own light over all of it, as through a fine cloth before the lens.
struct SoftGlow {
    float amount = 0.0f;                  // 0: none
    float contrast = 1.0f;                // higher: only what is brighter gives light
    bool operator==(const SoftGlow&) const = default;
};

// The picture as an old oil painting: grains of wrong colour, a canvas in light from one side, and cracks that grow towards the borders.
struct Painting {
    uint64_t cracks = 0, canvas = 0;      // texture handles with their tag, each over the whole picture. 0: no painting
    float grains = 0.32f;                 // share of the grains with a wrong colour
    float grain_amount = 0.05f;           // of that colour in them
    float grain_size = 0.8f;              // grains for each pixel across
    float relief = 0.4f;                  // of the canvas and the cracks in the light; 0: flat
    float light = 3.0f;                   // pi leaves the picture's brightness where it faces the light
    float soft = 0.5f;                    // 1: the light comes from everywhere
    float turn = 90.0f, tilt = 15.0f;     // degrees: from the right towards the bottom, and away from the eye
    float ground[3] = {1, 1, 1};          // colour under the paint, BT.709
    float crack_amount = 0.4f, crack_start = 0.7f;   // and the distance from the middle where they start; a border is 1 away from it
    bool operator==(const Painting&) const = default;
};

// Hot air: what lies far away shivers. The picture is moved by a smooth noise that rises.
struct Haze {
    float amount = 0.0f;                  // the largest shift, a share of the picture. 0: none
    float speed = 1.0f;                   // cells of the noise in a second
    float across = 10.0f, down = 10.0f;   // cells over the picture
    float start = 50.0f, range = 100.0f;  // metres along the view: nothing nearer than start moves; how much farther the full shift is
    bool operator==(const Haze&) const = default;
};

// Colour grading of the exposed scene, before the tone curve.
struct Grade {
    bool on = false;                      // false: nothing below is used
    float temperature = 6500.0f;          // K; lower makes the picture bluer (the light it corrects for)
    float tint = 0.0f;                    // -1 to 1, across the temperature's line: green or magenta light
    float gain[3] = {1, 1, 1};
    float hue = 0.0f;                     // degrees on the colour circle, from green towards red
    float saturation = 1.0f;
    float shadows[3] = {1, 1, 1}, midtones[3] = {1, 1, 1}, highlights[3] = {1, 1, 1};   // factors by brightness
    float range[4] = {0.0f, 0.18f, 0.6f, 1.0f};   // brightness where the shadows start to end and end, and the highlights start and are complete
    bool operator==(const Grade&) const = default;
};

// The picture as an old brown photograph, after the grading.
struct OldPhoto {
    bool on = false;
    float blue = -0.1f, red = 0.05f;      // the one colour it gets, as differences from the brightness (Cb and Cr of BT.601)
    float amount = 0.8f;                  // of the picture's own colours that go
    float tint[3] = {1.0f, 0.577558f, 0.0f}, tint_amount = 0.4f;   // a factor after it and the share of it
    bool operator==(const OldPhoto&) const = default;
};

// The shown picture turned into its negative.
struct Negative {
    float amount = 0.0f;                  // 0: none, 1: nothing else
    float power = 2.2f;                   // the negative is taken of this root of it
    bool operator==(const Negative&) const = default;
};

// Hajime Uchimura's curve (see shaders/final.frag): a power below `start`, a straight part, and a shoulder that nears the brightest value.
struct ToneCurve {
    float contrast = 1.0f, start = 0.18f, length = 0.42f, toe = 1.33f;
    float white = 1.531f;                 // the exposed scene's value that is shown as white on an ordinary display
    float peak = 4.762f;                  // the brightest value when the game makes an HDR10 picture of its own
    float nits = 168.0f;                  // brightness of 1.0 in that picture
    bool wide = true;                     // the curve works on BT.2020 colours, so bright saturated colours turn towards white
    bool p3 = false;                      // with wide: the scene's colours (its textures, light and sky) are meant as Display P3, not BT.709
    // How often the game stores the exposed picture with 6 bits for red and green and 5 for blue, the rest cut off, not rounded: on the way to
    // the curve and after it. Ours stores more, so what the game loses is taken away in one step.
    int cut_before = 0, cut_after = 0;
    bool native_hdr = false;             // captured graphics mode for this scene, independent of queued display changes
    bool operator==(const ToneCurve&) const = default;
};

// Colours along a line of even steps: the first and the last lie half a step inside the ends.
using Ramp = std::vector<std::array<float, 3>>;
inline std::array<float, 3> at(const Ramp& r, float place) {   // place: 0 to 1. The ramp is not empty
    const float x = std::clamp(place * static_cast<float>(r.size()) - 0.5f, 0.0f, static_cast<float>(r.size() - 1));
    const size_t i = static_cast<size_t>(x), j = std::min(i + 1, r.size() - 1);
    const float t = x - static_cast<float>(i);
    return {r[i][0] + (r[j][0] - r[i][0]) * t, r[i][1] + (r[j][1] - r[i][1]) * t, r[i][2] + (r[j][2] - r[i][2]) * t};
}

// Clouds on the sky's upper half, from a picture of it: across is the direction around, from +x over +z, down the height from straight up to
// the horizon. Each of its four channels has clouds of one kind.
struct Clouds {
    uint64_t map = 0;                     // the picture, as in own_materials.h. 0: no clouds
    float weights[4] = {1, 0, 0, 0};      // of the four kinds, together 1 at most
    float light_direction[3] = {0, 1, 0}; // towards the light that shades them, unit length
    float light_color[3] = {0, 0, 0};     // what a cloud in full light adds, in Sky's unit
    float moon_color[3] = {0, 0, 0};      // more of it where the light around the moon (Moon::halo) is 1
    float sky_behind = 0.0f;              // the part of the sky's light that is seen through the densest cloud
    float amount = 1.0f, density = 1.0f;  // factor for the picture's values, and the layers of that which lie over each other
    float above = 1.0f, below = 1.0f;     // factors for the cover, high up and low down
    float high = 1.0f, low = 0.0f;        // where the one starts to change and where the other is reached: the direction's y
    float flow[2] = {0, 0};               // the wind's way, along x and z
    float speed = 0.0f;                   // times that the clouds go that way in a second
    bool operator==(const Clouds&) const = default;
};

// Light around the sun, as a small cube map: six faces of kSize x kSize texels in Vulkan's order, for the direction (x, y, -z). It never changes.
struct SkyGlow {
    static constexpr uint32_t kSize = 256;
    std::vector<uint32_t> texels;         // three small floats each (VK_FORMAT_B10G11R11_UFLOAT_PACK32)
};

// The moon, a ball with a light on it, and the light around it.
struct Moon {
    uint64_t map = 0;                     // its picture, as in own_materials.h. 0: only the light around it
    float direction[3] = {0, 1, 0};       // towards it, unit length
    float size = 0.0f;                    // half its angle in radians, 0: not seen
    float light_direction[3] = {0, 1, 0}; // towards what lights it
    float color[3] = {0, 0, 0};           // of the picture's white in full light
    float halo_cosine = 1.0f;             // of the angle at which the light around it ends, 1: none
    float halo_color[3] = {0, 0, 0};
    std::array<float, 32> halo = {};      // the light from its end to the middle
    float halo_grain = 0.0f;              // how much a fine grain adds or takes, a share of halo_color
    bool operator==(const Moon&) const = default;
};

// The sky, where nothing solid is. Light here and in Fog is in the game's units: white stone in the sun is about 500.
struct Sky {
    Ramp ramp;                            // from straight up to straight down, by the height (y) of the direction. Empty: no sky is drawn
    Ramp around;                          // the same as the world's light and mirrors get it: without what is set for the drawn sky only. Empty: none
    float sun_direction[3] = {0, 1, 0};   // towards the sun, unit length
    float sun_size = 0.0f;                // half its angle in radians, 0: not seen
    float sun_color[3] = {0, 0, 0};       // added to the sky
    std::shared_ptr<const SkyGlow> glow[2];   // added too, times glow_gain. Null: none
    float glow_gain[2] = {0, 0};
    float saturation = 1.0f;              // of ramp and glow together, still to be done
    float glow_stops[2] = {0, 0}, glow_height[2] = {0, 1};   // stops of it low down and high up, and between which heights (y) they change
    Moon moon;
    Clouds clouds;
    bool partly = false;                  // there are clouds, a moon or a light around the sun that could not be read
    bool unread = false;                  // the game may draw one, but its settings could not be read: `ramp` is empty for that reason
};
// Whether anything of it is to be seen: not where it is black all over.
inline bool shows(const Sky& s) {
    const auto lit = [](const auto& c) { return c[0] > 0 || c[1] > 0 || c[2] > 0; };
    for (const auto& c : s.ramp)
        if (lit(c)) return true;
    return !s.ramp.empty() && ((s.sun_size > 0 && lit(s.sun_color)) || s.moon.size > 0 || s.clouds.map);
}

// Fog by distance. It has the colour of a second, simpler sky in the direction looked at, or one colour, or that of the light around the place.
struct Fog {
    Ramp ramp;                            // as Sky::ramp
    bool as_shown = false;                // the ramp is for EV 0, and counts 2^EV times what the eye goes to: so its colour looks the same in any light
    bool of_place = false;                // no ramp, but the colours of the cube Light::irradiance
    bool on() const { return of_place || !ramp.empty(); }
    bool has_origin = false;              // start and end count from origin, not from the camera
    float origin[3] = {0, 0, 0};
    Ramp curve;                           // by the way from start to end: the fog's share, and how much of extra_saturation and extra_stops counts
    float start = 0.0f, end = 10000.0f;   // from the camera
    float power = 1.0f;                   // of the way, before the curve
    // Of the fog's own colours, still to be done. Far away it is multiplied with 1 + extra_saturation, and the product ends at a pure colour.
    float own_saturation = 1.0f;          // of ramp or the place's colours, not the box's
    float extra_saturation = 0.0f, extra_stops = 0.0f;   // of the fog's colour, far away
    float saturation = 1.0f, brightness = 1.0f;          // factors for the finished colour where the fog is complete
    float over_cloth = 1.0f;              // factor for the fog's own colour where it lies over people's see-through cloth
    // Air of its own inside a box, instead of the fog above: one colour, from the camera, with the same curve and look.
    struct Box {
        bool on = false;
        float middle[3] = {0, 0, 0}, half[3] = {0, 0, 0};
        float margin[3] = {1, 1, 1};      // outside the box, until there is none of it
        float start = 0.0f, end = 100.0f, power = 1.0f;
        float color[3] = {0, 0, 0};
        bool as_shown = false;            // as above
        bool operator==(const Box&) const = default;
    } box;
    bool operator==(const Fog&) const = default;
};

// Fog by height: it gets denser downwards (or upwards) and with the distance. It comes over Fog.
struct HeightFog {
    Ramp ramp;                            // as in Fog
    bool as_shown = false, of_place = false;
    float own_saturation = 1.0f;          // as in Fog
    bool on() const { return of_place || !ramp.empty(); }
    bool over_sky = false;                // it hides the sky too
    bool to_ground = true;                // over water it is as thick as down to the ground under it, else as to the water's surface
    float full = 0.0f, none = 1.0f;       // heights in the world where it is complete and where it starts. Either can be the higher one
    float power = 1.0f;                   // of the way between them, before the curve
    float start = 0.0f, end = 1000.0f;    // from the camera
    float most = 1.0f;                    // its largest share
    float saturation = 1.0f, brightness = 1.0f, extra_saturation = 0.0f, extra_stops = 0.0f;   // as in Fog
    std::array<float, 32> curve = {};     // of the share by height, and by distance of the two extra values
    bool operator==(const HeightFog&) const = default;
};

// How sharp the camera shows what is not at the distance it is focused on. A point's blur is size * (1 - distance / its own distance along the
// view), 1 at most: that is 1/72 of a 16:9 picture's width, as the radius.
struct Lens {
    float size = 0.0f;                    // the blur of what is very far away. 0: all is sharp
    float distance = 6.0f;                // m
    bool front = false;                   // what is nearer than that gets soft too
    bool operator==(const Lens&) const = default;
};

// The camera's shutter: what moves in the picture leaves a trail as long as its way in the time that it is open.
struct Shutter {
    float open = 0.0f;                    // seconds. 0: no trails
    uint32_t points = 8;                  // that a trail is made of, with the one it belongs to
    float frame = 1.0f / 60;              // seconds that the game's last step took: what moved did so in this time
    bool operator==(const Shutter&) const = default;
};

// The picture is pulled towards a point: for a blow, a zoom into a fight, a cutscene's shock.
struct Streaks {
    float strength = 0.0f;                // 25.6: from everywhere up to the point itself, more: beyond it. 0: none
    uint32_t points = 8;                  // of the game's streaks, whose steps are part of how long they look
    float center[2] = {0.5f, 0.5f};       // shares of the picture, from the left and from the top
    bool operator==(const Streaks&) const = default;
};

// The picture behind a menu gets soft.
struct Soften {
    float radius = 0.0f;                  // the step between the points of a bell of 13, in pixels of a picture with 1440 lines. 0: none
    uint32_t repeats = 2;                 // times that the bell goes over the picture
    bool operator==(const Soften&) const = default;
};

// Time is turned back: a wave from the middle washes the world in two colours and makes negatives of people, a second one leaves the world grey and
// tinted and people as they are. That stays until it all runs backwards.
struct TimeBack {
    float progress = 0.0f;                // 0: none, 1: both waves have passed
    float parts[3] = {1.0f, 0.0f, 0.8f};  // of the time: the first wave, a rest, the second one
    float wash = 1.0f;                    // the share of the two colours
    std::array<float, 3> dark = {}, bright = {};   // for what is dark and what is bright, BT.709, as light after the exposure
    float tint_share = 1.0f;
    std::array<float, 3> tint = {1, 1, 1};
    bool operator==(const TimeBack&) const = default;
};

// Light of the sky that comes over the edges of far things, and lies over them as a thin veil. The things stay sharp.
struct SkyRim {
    float amount = 0.0f;                  // of it where it is complete, 0: none
    float gain = 1.0f;                    // of the sky's light
    // In caves: the light is that of the finished picture, where the open sky is or a thing of Scene::openings. These get none themselves, and the
    // open sky only adds its light: it does not cover what the light lies over.
    bool of_picture = false;
    float foot = 0.0f;                    // metres above the origin of such a thing, over which what is seen through it gets less and less of the light. 0: it gets none
    float start = 10.0f, end = 100.0f;    // along the camera's axis: from where on there is some, and where it is complete
    float weights[4] = {0.25f, 0.25f, 0.25f, 0.25f};   // of the sky softened in four sizes, the finest first. Together 1
    bool operator==(const SkyRim&) const = default;
};

// Colour that flows into the picture from one side, and the picture's edges in a colour, mostly black. Both after the bloom and before the grading.
// Places in the picture go from 0 to 1, from the left and from the top.
struct Wash {
    float amount = 0.0f;                  // 0: none
    float color[3] = {1, 1, 1};           // in the scene's primaries, on the picture with its exposure
    float angle = 0.0f;                   // radians. 0: from the top
    float middle[2] = {0.5f, 0.5f};
    float reach = 0.5f, softness = 0.2f;  // how near it comes to the middle
    bool operator==(const Wash&) const = default;
};
struct Edges {
    bool on = false;
    float color[3] = {0, 0, 0};           // what is left of the picture's colours
    float middle[2] = {0.5f, 0.5f};
    float end = 1.0f, width = 0.01f;      // distance from the middle where they are complete, and how far before it they start
    float power = 1.0f;
    float round = 0.0f;                   // 0: oval as the picture, 1: a circle
    bool operator==(const Edges&) const = default;
};

struct Effects {
    uint64_t view = 0;                    // tells the game's views apart: another one's exposure does not go on from this one's
    Exposure exposure;
    // The exposure of the picture with which the game's eye last began anew, when that was an earlier one. Where ours did not draw that picture (nothing was
    // ready, a menu, black between two places), our eye begins with it and goes on from there by the clock: its curves can be others by now, and in a talk the
    // clock can stand. The first picture that is read of a view counts as one too. Null: this is that picture, or none is known.
    std::shared_ptr<const Exposure> eye_began;
    Lens lens;
    Shutter shutter;
    Streaks streaks;
    Soften soften;
    TimeBack time_back;
    Bloom bloom;
    SoftGlow soft_glow;
    SoftGlow people_glow;                 // the same over people alone, before the fog
    Haze haze;
    Grade grade;
    OldPhoto old_photo;
    Negative negative;
    Painting painting;
    ToneCurve tone;
    float sharpness = 0.0f;               // of a picture that an upscaler made, 1: a third of what a point differs from its neighbours is added
    Sky sky;
    Fog fog;
    HeightFog height_fog;
    Wash wash;
    Edges edges;
    SkyRim rim;
    std::shared_ptr<const Particles> particles;   // null: none
    bool glow_as_drawn = false;           // [gfx] own_glow_width: bloom, soft_glow, soften and rim reach a number of points of the picture they are made on, and not the console's share of it
};

}  // namespace nxrt::own
