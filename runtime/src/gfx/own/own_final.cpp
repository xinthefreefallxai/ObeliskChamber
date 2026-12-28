// SPDX-License-Identifier: GPL-3.0-or-later
// Our own renderer's last step (own_final.h).
#include "own_final.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <string>

#include "nxrt/log.h"
#include "own_covered.h"
#include "own_sky.h"
#include "own_lighting.h"
#include "own_orders.h"
#include "own_pipelines.h"

namespace nxrt::own {
namespace {
constexpr VkFormat kFormats[3] = {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_A2B10G10R10_UNORM_PACK32};   // by Output::Encoding
// The present pass samples the picture in a fragment shader, FSR 1 and NIS in a compute shader.
constexpr VkPipelineStageFlags2 kReaders = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
constexpr uint32_t kSmallest = 32;        // a picture with a shorter side than this gets no bloom
constexpr double kWaitStep = 0.1;        // one loading hitch cannot consume the whole hold
constexpr float kDarkTarget = 1e-7f;     // negligible light without a probe, well below its sampling floor
constexpr double kHold = 0.5;            // give a room time to load, then let the eye adapt to the light available
// Where the game's clock was not read, ours with the game's limits: no step is longer than four of its frames, and after more than 14 without a picture (a menu,
// loading) the eye goes on from where it was with an ordinary one.
constexpr double kGameFrame = 1 / 59.94, kLongStep = 4 * kGameFrame, kPause = 14 * kGameFrame, kPlainStep = 2 * kGameFrame;
#include "shaders/spv/final.frag.inc"
#include "shaders/spv/final.vert.inc"
#include "shaders/spv/final_blur.frag.inc"
#include "shaders/spv/final_down.frag.inc"
#include "shaders/spv/final_grid.comp.inc"
#include "shaders/spv/final_grid_blur.comp.inc"
#include "shaders/spv/final_grid_fall.comp.inc"
#include "shaders/spv/final_meter.comp.inc"
#include "shaders/spv/final_sharpen.frag.inc"
#include "shaders/spv/final_soft.frag.inc"
#include "shaders/spv/final_spot.comp.inc"

constexpr size_t kLift = 1024;            // the most samples of a curve, as the reader of the settings and shaders/final_spot.comp have it
struct SpotData {
    float position[3], floor;
    float count, count_people, indoors, from, span;
    uint32_t fixed_sun;
    float lift[2][kLift];    // the place's and the people's
};

struct FinalUniforms {                    // as shaders/final.frag has it
    float curve[4];
    float range[4];
    float light[4];
    uint32_t mode[4];
    float balance[3][4], filter_color[4], grey[4], old_photo[4], old_photo_color[4], negative[4], contrast[4], contrast_cells[4], haze[4], haze_far[4], paint[4][4];
    float bands[3][4], range_of_bands[4];
    float ray_middle[4], ray_right[4], ray_up[4];
    FogNumbers air;
    float rim[4], rim_weights[4];
    float wash[4], wash_shape[4], wash_turn[4], edges[4], edges_shape[4];
    float kept[4], kept_after[4];
};
struct MeterPush { float area[2], low, high, slope, bias, offset, above, min_ev, max_ev, unit, up, down, least, limit[2], anew, people[5]; };
struct DownPush { float bright[4], limit[2], exposure, automatic, part[2]; int32_t reads[2]; };
struct GridPush { float cell[2], limit[2], unit; };
struct FallPush { float scale; };
struct BlurPush { float step[2], limit[2]; };
struct SoftPush { float step[2], limit[2], contrast, exposure, amount; int32_t taps; };
struct SharpenPush { int32_t last[2]; float strength; uint32_t encoding; };
// What is left of red, green and blue after they were stored `times` with 6, 6 and 5 bits and the rest cut off. A value m * 2^n (m from 1 to 2)
// loses half of the last bit on average, 2^-(bits + 1) / m of itself, and the mean of 1 / m is 1 / (2 ln 2).
void kept_of(float (&out)[4], int times) {
    for (int i = 0; i < 3; ++i) out[i] = static_cast<float>(std::pow(1 - 0.7213475 * std::exp2(i < 2 ? -7 : -6), times));
}
constexpr uint32_t kBloomPush = std::max({sizeof(DownPush), sizeof(BlurPush), sizeof(SoftPush)});

// ---- Colour grading: everything that is linear becomes two matrices ----
using Matrix = std::array<std::array<double, 3>, 3>;
Matrix operator*(const Matrix& a, const Matrix& b) {
    Matrix m = {};
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j)
            for (int k = 0; k < 3; ++k) m[i][j] += a[i][k] * b[k][j];
    return m;
}
Matrix inverse(const Matrix& m) {
    Matrix out;
    const auto minor = [&](int i, int j) {
        const int a = (i + 1) % 3, b = (i + 2) % 3, c = (j + 1) % 3, d = (j + 2) % 3;
        return m[a][c] * m[b][d] - m[a][d] * m[b][c];
    };
    const double det = m[0][0] * minor(0, 0) + m[0][1] * minor(0, 1) + m[0][2] * minor(0, 2);
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) out[j][i] = minor(i, j) / det;
    return out;
}
Matrix diagonal(double r, double g, double b) { return {{{r, 0, 0}, {0, g, 0}, {0, 0, b}}}; }

// The colour of a glowing body, in CIE 1960's u and v (M. Krystek's fit of 1985) and in x and y (B. Kang and others' of 2002, from 4000 K up).
struct Uv { double u, v; };
Uv glowing(double t) {
    return {((1.28641212e-7 * t + 1.54118254e-4) * t + 0.860117757) / ((7.08145163e-7 * t + 8.42420235e-4) * t + 1),
            ((4.20481691e-8 * t + 4.22806245e-5) * t + 0.317398726) / ((1.61456053e-7 * t - 2.89741816e-5) * t + 1)};
}
struct Xy { double x, y; };
Xy xy_of(Uv c) {
    const double d = 2 * c.u - 8 * c.v + 4;
    return {3 * c.u / d, 2 * c.v / d};
}
// What the eye's three receptors see of that light (Bradford), at brightness 1. tint goes across the line of temperatures.
constexpr Matrix kBradford = {{{0.8951, 0.2664, -0.1614}, {-0.7502, 1.7135, 0.0367}, {0.0389, -0.0685, 1.0296}}};
std::array<double, 3> white_response(double t, double tint) {
    const bool hot = t > 4000;
    if (hot) t *= 1.4388 / 1.438;          // of the constant in Planck's law, as it was known then
    const Uv body = glowing(t);
    // The line's direction there. The game leaves the squares of the two denominators out of it, which turns it a little.
    const double du = (-1.5317699909 * t - 1916156.25) * t - 1137581184.0, dv = (-308.606995 * t - 705674.0) * t + 1974715392.0;
    const double length = std::hypot(du, dv), across = tint * 0.05 / length;
    Xy c = xy_of({body.u + dv * across, body.v - du * across});
    if (hot) {
        const double x = ((-3025846900.0 / t + 2107037.9) / t + 222.6347) / t + 0.24039, y = ((3.081758 * x - 5.8733867) * x + 3.75112997) * x - 0.37001483;
        const Xy from = xy_of(body);
        c = {x + c.x - from.x, y + c.y - from.y};
    }
    c.y = std::max(c.y, 1e-3);
    const double xyz[3] = {c.x / c.y, 1, (1 - c.x - c.y) / c.y};
    std::array<double, 3> out;
    for (int i = 0; i < 3; ++i) {
        const double seen = kBradford[i][0] * xyz[0] + kBradford[i][1] * xyz[1] + kBradford[i][2] * xyz[2];
        out[i] = std::abs(seen) > 1e-4 ? seen : 1e-4;   // below 0 for the blue of a very warm light with some tint, as in the game: no real light, but a smooth way there
    }
    return out;
}
void put(const Matrix& m, float (&to)[3][4]) {
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) to[i][j] = static_cast<float>(m[i][j]);
}
// The game grades in the space the curve works in. The tints of dark, middle and bright parts are turned into it; the filter is taken as it is.
void grade(const Grade& g, const ToneCurve& tone, FinalUniforms& u) {
    constexpr Matrix kFrom2020 = {{{0.6369580, 0.1446169, 0.1688810}, {0.2627002, 0.6779981, 0.0593017}, {0.0000000, 0.0280727, 1.0609851}}};
    const auto from = white_response(g.temperature, g.tint), to = white_response(6500, 0);
    const Matrix into = kBradford * kFrom2020;
    put(inverse(into) * diagonal(to[0] / from[0], to[1] / from[1], to[2] / from[2]) * into, u.balance);
    const float look[4] = {g.gain[0], g.gain[1], g.gain[2], g.hue / 360}, grey[2][4] = {{0.2126f, 0.7152f, 0.0722f, g.saturation}, {0.2627f, 0.6780f, 0.0593f, g.saturation}};
    std::memcpy(u.filter_color, look, sizeof look);
    std::memcpy(u.grey, grey[tone.wide], sizeof u.grey);
    int band = 0;
    for (const auto* c : {&g.shadows, &g.midtones, &g.highlights}) {
        const std::array<float, 3> stored = {(*c)[0], (*c)[1], (*c)[2]}, to_use = tone.wide ? turned(kBt709ToBt2020, stored) : stored;
        std::copy(to_use.begin(), to_use.end(), u.bands[band++]);
    }
    std::memcpy(u.range_of_bands, g.range, sizeof g.range);
    for (const int i : {0, 2}) u.range_of_bands[i + 1] = std::max(g.range[i + 1], g.range[i] + 1e-4f);   // smoothstep needs a width
    u.mode[3] |= 1;
}
void old_looks(const Effects& e, FinalUniforms& u) {
    if (const OldPhoto& o = e.old_photo; o.on) {
        const float look[4] = {o.blue, o.red, o.amount, o.tint_amount};
        const auto tint = e.tone.wide ? turned(kBt709ToBt2020, {o.tint[0], o.tint[1], o.tint[2]}) : std::array{o.tint[0], o.tint[1], o.tint[2]};
        std::memcpy(u.old_photo, look, sizeof look);
        std::copy(tint.begin(), tint.end(), u.old_photo_color);
        u.mode[3] |= 2;
    }
    if (const Negative& n = e.negative; n.amount > 0) {
        const float power = std::max(n.power, 1.0f), look[4] = {power, 1 / power, n.amount, std::max(e.tone.white, 0.01f) * u.range[1]};
        std::memcpy(u.negative, look, sizeof look);
    }
}

void wash(const Effects& e, const Context& c, FinalUniforms& u) {
    const Wash& w = e.wash;
    const Edges& g = e.edges;
    // Without softness there is none wherever its reach has not ended. Where it has, the power would be 0 to the 0: a small one stands for it there.
    const float far = std::hypot(std::max(std::abs(w.middle[0]), std::abs(1 - w.middle[0])), std::max(std::abs(w.middle[1]), std::abs(1 - w.middle[1]))) * w.reach;
    const bool none = !(w.softness > 0) && far < 0.999f;
    const float color[4] = {w.color[0], w.color[1], w.color[2], none ? 0.0f : w.amount}, shape[4] = {w.middle[0], w.middle[1], w.reach, w.softness > 0 ? w.softness : 1e-3f};
    std::memcpy(u.wash, color, sizeof color);
    std::memcpy(u.wash_shape, shape, sizeof shape);
    const float turn[4] = {std::cos(w.angle), std::sin(w.angle), g.on ? std::max(g.power, 1e-3f) : 0.0f, c.viewport.height < 0 ? 0.0f : 1.0f};
    std::memcpy(u.wash_turn, turn, sizeof turn);
    const float across = (static_cast<float>(c.extent.width) / static_cast<float>(c.extent.height) - 1) * g.round + 1;
    const float edges[4] = {g.color[0], g.color[1], g.color[2], across}, bounds[4] = {g.middle[0], g.middle[1], g.end, -1 / std::max(g.width, 1e-6f)};
    std::memcpy(u.edges, edges, sizeof edges);
    std::memcpy(u.edges_shape, bounds, sizeof bounds);
}

// The cube with the colours of fog that takes those of its place. Null: this fog has other ones, or the cube is not there.
VkImageView place_light(const Shared& shared, const Context& c) {
    const Effects* e = c.scene ? c.scene->effects.get() : nullptr;
    if (!e || !(e->fog.of_place || e->height_fog.of_place)) return VK_NULL_HANDLE;
    const auto& light = c.scene->light;
    return light ? shared.cube(light->irradiance) : VK_NULL_HANDLE;
}

template<size_t n> void limit_of(float (&uv)[n], VkExtent2D area, VkExtent2D whole) {
    uv[0] = (static_cast<float>(area.width) - 0.5f) / static_cast<float>(whole.width);
    uv[1] = (static_cast<float>(area.height) - 0.5f) / static_cast<float>(whole.height);
}
void painting(const Painting& p, const ToneCurve& tone, const Context& c, FinalUniforms& u) {
    constexpr float kDegree = 0.01745329252f;
    // Grains are as large as with 1440 lines (guess: what the look was made for). With more they would vanish.
    // The relief of the cracks is taken between points as far apart as with 1080 lines, where the game's picture is right: nearer to each other two
    // points are often the same one of the cracks' picture, and the relief grows weaker with every line more.
    const float down = std::min(static_cast<float>(c.extent.height), 1440.0f);
    const float across = down * static_cast<float>(c.extent.width) / static_cast<float>(c.extent.height);
    const auto ground = tone.wide ? turned(kBt709ToBt2020, {p.ground[0], p.ground[1], p.ground[2]}) : std::array{p.ground[0], p.ground[1], p.ground[2]};
    const float side = std::sin(p.tilt * kDegree);
    const float v[4][4] = {{p.grains, p.grain_amount, p.grain_size * across, p.grain_size * down},
                           {ground[0], ground[1], ground[2], p.crack_amount},
                           {side * std::cos(p.turn * kDegree), side * std::sin(p.turn * kDegree), std::cos(p.tilt * kDegree), p.soft},
                           {p.relief, p.crack_start, p.light / 3.14159265f, 1 / std::min(down, 1080.0f)}};
    std::memcpy(u.paint, v, sizeof v);
}
// Over the way from a fog's start to its end. The game divides as it stands: an end before the start turns the fog round, and both in one place are a step.
float over_way(float start, float end) { return 1 / (end != start ? end - start : 1e-20f); }
constexpr uint32_t kFogAsShown = 4 | 8 | 16;           // of FogNumbers::kind[2]
// The fog's numbers. Fog in the colours of its place is left out when there is no cube.
FogNumbers fog_numbers(const Effects& e, const Context& c, bool place) {
    FogNumbers n;
    const Fog& f = e.fog;
    const HeightFog& h = e.height_fog;
    const float scale = light_scale(c.scene->light);
    n.shown[2] = 1e-4f * scale;
    for (int i = 0; i < 3; ++i) {
        n.eye[i] = c.uniforms->eye[i];
        n.far_origin[i] = f.has_origin ? f.origin[i] : n.eye[i];
    }
    if (h.of_place ? place : !h.ramp.empty()) {
        n.kind[2] |= h.of_place ? 2 : h.as_shown ? 8 : 0;
        n.kind[0] = 1;
        n.kind[1] = h.over_sky;
        n.kind[3] = h.to_ground;             // the last step looks again, whether there is a ground
        const float deep = h.none - h.full;
        const float height[4] = {h.none, 1 / (deep != 0 ? std::copysign(std::max(std::abs(deep), 1e-20f), deep) : 1e-20f), h.power, h.most};   // at 0 it is complete below
        const float distance[4] = {-h.start, 1 / std::max(h.end - h.start, 0x1p-23f), h.extra_saturation, h.extra_stops};
        std::memcpy(n.height, height, sizeof height);
        std::memcpy(n.height_far, distance, sizeof distance);
        n.height_look[0] = h.saturation;
        n.height_look[1] = h.brightness;
        n.height_look[2] = h.own_saturation;
        std::copy(h.curve.begin(), h.curve.end(), n.height_curve);
        for (uint32_t row = 0; row < kFogRows && !h.of_place; ++row) {
            const auto color = at(h.ramp, (static_cast<float>(row) + 0.5f) / kFogRows);
            for (int i = 0; i < 3; ++i) n.height_ramp[row][i] = color[i] * scale;
        }
    }
    if (f.of_place ? !place : f.ramp.empty()) return n;
    n.kind[2] |= f.of_place ? 1 : f.as_shown ? 4 : 0;
    n.away[0] = -f.start;
    n.away[1] = over_way(f.start, f.end);
    n.away[2] = f.power;
    n.away[3] = 1;
    n.far_look[0] = f.extra_saturation;
    n.far_look[1] = f.extra_stops;
    n.far_look[2] = f.saturation;
    n.far_look[3] = f.brightness;
    n.far_origin[3] = f.over_cloth;
    n.shown[1] = f.own_saturation;
    for (uint32_t row = 0; row < kFogRows; ++row) {
        const float root = static_cast<float>(row) / (kFogRows - 1), way = row ? kFogCorner + (1 - kFogCorner) * root * root : 0;   // both ends are exact: no fog before its start
        const auto color = f.of_place ? std::array<float, 3>{} : at(f.ramp, (static_cast<float>(row) + 0.5f) / kFogRows), share = f.curve.empty() ? std::array<float, 3>{way, way, way} : at(f.curve, way);
        for (int i = 0; i < 3; ++i) {
            n.far_ramp[row][i] = color[i] * scale;
            n.far_curve[row][i] = share[i];
        }
    }
    if (const Fog::Box& b = f.box; b.on) {
        for (int i = 0; i < 3; ++i) {
            n.box_middle[i] = b.middle[i];
            n.box_half[i] = b.half[i];
            n.box_slope[i] = 1 / std::max(b.margin[i], 1e-6f);
            n.box_color[i] = b.color[i] * scale;
        }
        n.kind[2] |= b.as_shown ? 16 : 0;
        n.box_middle[3] = 1;
        n.box_half[3] = -b.start;
        n.box_slope[3] = over_way(b.start, b.end);
        n.box_color[3] = b.power;
    }
    return n;
}
void hot_air(const Haze& z, const Context& c, const ViewRays& r, FinalUniforms& u) {
    if (z.amount == 0) return;
    const auto depth_at = [&](float metres) { return r.depth_scale / std::max(metres, 1e-3f) + r.depth_offset; };
    const float haze[4] = {std::fmod(c.scene->world ? c.scene->world->time * z.speed : 0.0f, 65536.0f), z.across, z.down, z.amount};
    std::memcpy(u.haze, haze, sizeof haze);
    u.haze_far[0] = depth_at(z.start);
    u.haze_far[1] = depth_at(z.start + std::max(z.range, 1e-3f));
    float limit[2];
    limit_of(limit, c.area.extent, c.extent);
    std::copy_n(limit, 2, u.haze_far + 2);
}
void fog(const Effects& e, const Context& c, const FogNumbers& air, VkImageView depth, FinalUniforms& u) {
    const ViewRays r = view_rays(*c.uniforms);
    if (!r.ok) return;
    for (int i = 0; i < 3; ++i) {
        u.ray_middle[i] = r.middle[i];
        u.ray_right[i] = r.right[i];
        u.ray_up[i] = r.up[i];
    }
    u.ray_middle[3] = r.depth_scale;
    u.ray_right[3] = r.depth_offset;
    u.ray_up[3] = c.viewport.height < 0 ? 1.0f : 0.0f;
    if (!c.bends_later) hot_air(e.haze, c, r, u);
    if (const SkyRim& s = e.rim; c.rim[0] && s.amount > 0) {
        const float gain = std::max(s.gain, 1e-30f);          // its sign says whether there are marks, also for a black sky
        const float rim[4] = {s.amount, -s.start, over_way(s.start, s.end), c.rim_marks ? -gain : gain};
        std::memcpy(u.rim, rim, sizeof rim);
        std::memcpy(u.rim_weights, s.weights, sizeof s.weights);
    }
    u.air = air;
    u.air.kind[3] = u.air.kind[0] && e.height_fog.to_ground && c.ground_depth && c.ground_depth != depth;
}

VkExtent2D level_extent(VkExtent2D e, uint32_t level) { return {std::max(e.width >> (level + 1), 1u), std::max(e.height >> (level + 1), 1u)}; }
// The part of a level that holds a picture.
VkExtent2D level_area(VkExtent2D whole, VkExtent2D area, uint32_t level) {
    const VkExtent2D e = level_extent(whole, level);
    const uint32_t round = (2u << level) - 1;
    return {std::min((area.width + round) >> (level + 1), e.width), std::min((area.height + round) >> (level + 1), e.height)};
}
// The size of the picture that the bloom is made from. Its reach is a number of pixels, and on a TV the game shows 1440 lines, so a picture with more lines is
// taken as if it had those: the glow keeps its share of the picture. Never less than half of the lines: a read between four pixels is the mean of
// no more than 2x2, and a bright one that is left out would flicker.
// as_drawn (Effects::glow_as_drawn): it is made from the picture as it is.
VkExtent2D bloom_part(VkExtent2D e, VkExtent2D whole, bool as_drawn) {
    constexpr uint32_t kLines = 1440;
    const uint32_t lines = std::max(kLines, (whole.height + 1) / 2);
    if (as_drawn || whole.height <= lines) return e;
    const auto part = [&](uint32_t n) { return static_cast<uint32_t>((uint64_t{n} * lines + whole.height - 1) / whole.height); };
    return {part(e.width), part(e.height)};
}
VkExtent2D bloom_extent(VkExtent2D whole, uint32_t level, bool as_drawn) { return level_extent(bloom_part(whole, whole, as_drawn), level); }
VkExtent2D bloom_area(VkExtent2D whole, VkExtent2D area, uint32_t level, bool as_drawn) {
    return level_area(bloom_part(whole, whole, as_drawn), bloom_part(area, whole, as_drawn), level);
}
void memory_barrier(VkCommandBuffer cb, VkPipelineStageFlags2 src_stage, VkAccessFlags2 src_access, VkPipelineStageFlags2 dst_stage, VkAccessFlags2 dst_access) {
    VkMemoryBarrier2 b = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    b.srcStageMask = src_stage;
    b.srcAccessMask = src_access;
    b.dstStageMask = dst_stage;
    b.dstAccessMask = dst_access;
    VkDependencyInfo di = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.memoryBarrierCount = 1;
    di.pMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cb, &di);
}
// Starts a pass that writes all of `area`; what was in the image is lost. pass_end leaves it readable by fragment shaders.
// keep: draw on what the target holds; pass_end left it for reading.
void pass_begin(VkCommandBuffer cb, const gfx::Image& target, VkExtent2D area, bool keep = false) {
    image_barrier(cb, target.image, VK_IMAGE_ASPECT_COLOR_BIT, keep ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
                  VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, kReaders, 0, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                  VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | (keep ? VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT : 0));
    VkRenderingAttachmentInfo ca = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    ca.imageView = target.view;
    ca.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    ca.loadOp = keep ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    ca.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea.extent = area;
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &ca;
    vkCmdBeginRendering(cb, &ri);
    const VkViewport whole = {0, 0, static_cast<float>(target.extent.width), static_cast<float>(target.extent.height), 0, 1};
    const VkRect2D scissor = {{0, 0}, area};
    vkCmdSetViewport(cb, 0, 1, &whole);
    vkCmdSetScissor(cb, 0, 1, &scissor);
}
void pass_end(VkCommandBuffer cb, const gfx::Image& target) {
    vkCmdEndRendering(cb);
    image_barrier(cb, target.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                  VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, kReaders, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
}
bool make_image(gfx::Device& dev, VkExtent2D extent, VkFormat format, const char* name, gfx::Image* out, VkImageUsageFlags usage = 0) {
    gfx::ImageDesc id;
    id.width = extent.width;
    id.height = extent.height;
    id.format = format;
    id.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | usage;
    id.name = name;
    std::string why;
    if (dev.create_image(id, out, &why) == VK_SUCCESS) return true;
    NXLOG_E("own", "%s, %ux%u: %s", name, extent.width, extent.height, why.c_str());
    return false;
}
// Writes the image bindings 0.. and one buffer binding of a set.
void write_set(VkDevice d, VkDescriptorSet set, VkSampler sampler, std::initializer_list<VkImageView> images, uint32_t buffer_binding, VkBuffer buffer) {
    VkDescriptorImageInfo infos[3];
    const VkDescriptorBufferInfo bi = {buffer, 0, VK_WHOLE_SIZE};
    VkWriteDescriptorSet w[4];
    uint32_t n = 0;
    for (const VkImageView v : images) {
        infos[n] = {sampler, v, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
        w[n] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, n, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &infos[n], nullptr, nullptr};
        ++n;
    }
    w[n++] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, buffer_binding, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &bi, nullptr};
    vkUpdateDescriptorSets(d, n, w, 0, nullptr);
}
void write_image(VkDevice d, VkDescriptorSet set, uint32_t binding, VkSampler sampler, VkImageView view, VkDescriptorType type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) {
    const VkDescriptorImageInfo info = {sampler, view, type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    const VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, binding, 0, 1, type, &info, nullptr, nullptr};
    vkUpdateDescriptorSets(d, 1, &w, 0, nullptr);
}
// The sky's light over far things and the light of the place, for shaders/final.frag. `other` stands in where there is none of the first.
void write_light(VkDevice d, VkDescriptorSet set, VkSampler sampler, const Context& c, VkImageView other, VkImageView place) {
    constexpr uint32_t kCount = std::extent_v<decltype(Context::rim)>;
    VkDescriptorImageInfo infos[kCount];
    for (uint32_t i = 0; i < kCount; ++i) infos[i] = {sampler, c.rim[i] ? c.rim[i] : other, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    const VkDescriptorImageInfo cube = {sampler, place, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    const VkWriteDescriptorSet w[2] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 6, 0, kCount, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, infos, nullptr, nullptr},
                                       {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 7, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &cube, nullptr, nullptr}};
    vkUpdateDescriptorSets(d, 2, w, 0, nullptr);
    write_image(d, set, 13, sampler, c.rim_marks ? c.rim_marks : other);   // looked at with SkyRim::of_picture only
}
}  // namespace

// An ordinary display's white is the brightest there is. For the others as the runtime can extend the game's own curve (hdr_tonemap_patch.h).
float Final::brightest(const Output& out, const Effects* e) {
    const float white = e ? std::max(e->tone.white, 0.01f) : 1.0f;
    if (out.encoding == Output::Encoding::Linear) return std::max(white, out.peak);
    return e && out.encoding == Output::Encoding::Pq ? std::max(white, e->tone.peak) : white;
}

bool Final::init(const Shared& shared) {
    d_ = shared.dev->device();
    barriers_for(*shared.dev);
    constexpr VkDescriptorType kImage = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kStorage = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                               kUniform = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    constexpr VkShaderStageFlags kFs = VK_SHADER_STAGE_FRAGMENT_BIT, kCs = VK_SHADER_STAGE_COMPUTE_BIT;
    meter_layout_ = make_set_layout(d_, {{0, kImage, 1, kCs, nullptr}, {1, kStorage, 1, kCs, nullptr}, {2, kStorage, 1, kCs, nullptr}});
    bloom_layout_ = make_set_layout(d_, {{0, kImage, 1, kFs, nullptr}, {1, kImage, 1, kFs, nullptr}, {2, kStorage, 1, kFs, nullptr}});
    show_layout_ = make_set_layout(d_, {{0, kImage, 1, kFs, nullptr}, {1, kImage, 1, kFs, nullptr}, {2, kImage, 1, kFs, nullptr},
                                        {3, kUniform, 1, kFs, nullptr}, {4, kStorage, 1, kFs, nullptr}, {5, kImage, 1, kFs, nullptr},
                                        {6, kImage, std::extent_v<decltype(Context::rim)>, kFs, nullptr}, {7, kImage, 1, kFs, nullptr}, {9, kImage, 1, kFs, nullptr},
                                        {10, kImage, 1, kFs, nullptr}, {11, kImage, 1, kFs, nullptr}, {12, kImage, 1, kFs, nullptr}, {13, kImage, 1, kFs, nullptr},
                                        {14, kImage, 1, kFs, nullptr}});
    sharpen_layout_ = make_set_layout(d_, {{0, kImage, 1, kFs, nullptr}});
    if (!meter_layout_ || !bloom_layout_ || !show_layout_ || !sharpen_layout_ || !sharpen_sets_.init(d_, sharpen_layout_, {{kImage, 1}}, kSlots) || !meter_sets_.init(d_, meter_layout_, {{kImage, 1}, {kStorage, 2}}, 2 * kSlots) ||
        !bloom_sets_.init(d_, bloom_layout_, {{kImage, 2}, {kStorage, 1}}, kSlots * kSmallDraws) ||
        !show_sets_.init(d_, show_layout_, {{kImage, 15}, {kUniform, 1}, {kStorage, 1}}, kSlots) ||
        !fog_sets_.init(d_, show_layout_, {{kImage, 15}, {kUniform, 1}, {kStorage, 1}}, kSlots) || !open_sets_.init(d_, show_layout_, {{kImage, 15}, {kUniform, 1}, {kStorage, 1}}, kSlots) ||
        !bend_sets_.init(d_, show_layout_, {{kImage, 15}, {kUniform, 1}, {kStorage, 1}}, kSlots))
        return false;
    const VkPushConstantRange meter_push = {kCs, 0, sizeof(MeterPush)}, bloom_push = {kFs, 0, kBloomPush}, show_push = {kFs, 0, sizeof(uint32_t)};
    meter_pipe_layout_ = make_pipeline_layout(d_, {meter_layout_}, &meter_push);
    bloom_pipe_layout_ = make_pipeline_layout(d_, {bloom_layout_}, &bloom_push);
    show_pipe_layout_ = make_pipeline_layout(d_, {show_layout_}, &show_push);
    const VkPushConstantRange sharpen_push = {kFs, 0, sizeof(SharpenPush)};
    sharpen_pipe_layout_ = make_pipeline_layout(d_, {sharpen_layout_}, &sharpen_push);
    gfx::ImageDesc cube, block;                              // a layout without optional features has every image, also those that a picture does not read
    cube.format = block.format = VK_FORMAT_R8G8B8A8_UNORM;
    cube.flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    cube.array_layers = 6;
    block.type = VK_IMAGE_TYPE_3D;
    if (shared.dev->create_image(cube, &no_cube_) != VK_SUCCESS || shared.dev->create_image(block, &no_block_) != VK_SUCCESS) return false;
    if (shared.lighting) {
        spot_layout_ = make_pipeline_layout(d_, {meter_layout_, shared.lighting->layout()}, &meter_push);
        if (!spot_layout_) return false;
        for (uint32_t i = 0; i < 2 * kSlots; ++i) {
            auto& b = spot_data_[i];
            if (shared.dev->create_buffer(sizeof(SpotData), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, gfx::MemoryUse::Upload, &b,
                                          "own spot meter") != VK_SUCCESS || !b.mapped) return false;
            write_set(d_, meter_sets_[i], VK_NULL_HANDLE, {}, 2, b.buffer);
        }
    }
    VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.magFilter = si.minFilter = VK_FILTER_LINEAR;
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampler_ = make_sampler(d_, si);
    if (!meter_pipe_layout_ || !bloom_pipe_layout_ || !show_pipe_layout_ || !sharpen_pipe_layout_ || !sampler_) return false;

    for (auto* buffers : {&uniforms_, &fog_uniforms_, &open_uniforms_, &bend_uniforms_})
        for (gfx::Buffer& b : *buffers)
            if (shared.dev->create_buffer(sizeof(FinalUniforms), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, gfx::MemoryUse::Upload, &b, "own final settings") != VK_SUCCESS || !b.mapped)
                return false;
    for (gfx::Buffer& b : read_)
        if (shared.dev->create_buffer(kExposureBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, gfx::MemoryUse::Readback, &b, "own exposure for the log") != VK_SUCCESS || !b.mapped) return false;
    for (gfx::Buffer& b : fog_numbers_)
        if (shared.dev->create_buffer(sizeof(FogNumbers), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, gfx::MemoryUse::Upload, &b, "own fog") != VK_SUCCESS || !b.mapped) return false;
    if (shared.dev->create_buffer(2 * kExposureBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, gfx::MemoryUse::GpuOnly, &exposure_, "own exposure") != VK_SUCCESS)
        return false;
    // Three quarters of the memory RGBA16F needs, and it holds no negative light. Drawing to it is optional in Vulkan, though every PC driver has it.
    const auto can = [&](VkFormat f, VkFormatFeatureFlags needs) {
        VkFormatProperties fp = {};
        vkGetPhysicalDeviceFormatProperties(shared.dev->physical(), f, &fp);
        return (fp.optimalTilingFeatures & needs) == needs;
    };
    constexpr VkFormatFeatureFlags kDrawn = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
    // The ten-bit one is optional too. An ordinary display does without it: nothing is sharpened then.
    const bool ten_bits = can(kFormats[kShowPq], kDrawn);
    bloom_format_ = can(VK_FORMAT_B10G11R11_UFLOAT_PACK32, kDrawn | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) ? VK_FORMAT_B10G11R11_UFLOAT_PACK32 : VK_FORMAT_R16G16B16A16_SFLOAT;

    VkShaderModule vs = make_module(d_, kFinalVert, sizeof kFinalVert), show = make_module(d_, kFinalFrag, sizeof kFinalFrag),
                   down = make_module(d_, kFinalDownFrag, sizeof kFinalDownFrag), blur = make_module(d_, kFinalBlurFrag, sizeof kFinalBlurFrag),
                   soft = make_module(d_, kFinalSoftFrag, sizeof kFinalSoftFrag),
                   meter = make_module(d_, kFinalMeterComp, sizeof kFinalMeterComp), sharpen = make_module(d_, kFinalSharpenFrag, sizeof kFinalSharpenFrag);
    bool ok = vs && show && down && blur && soft && meter && sharpen;
    const VkPipelineColorBlendAttachmentState larger = {VK_TRUE, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE, VK_BLEND_OP_MAX, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE, VK_BLEND_OP_MAX,
                                                        VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT};
    const VkPipelineColorBlendAttachmentState added = {VK_TRUE, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE, VK_BLEND_OP_ADD, VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, VK_BLEND_OP_ADD,
                                                       VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT};
    // Alpha is what is left of the scene's light.
    const VkPipelineColorBlendAttachmentState over = {VK_TRUE, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_OP_ADD, VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, VK_BLEND_OP_ADD,
                                                      VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT};
    for (uint32_t i = 0; i < kPipes && ok; ++i) {
        const bool shows = i <= kShowPq || i >= kFogOver;
        const uint32_t encoding = i >= kPlainSrgb ? i - kPlainSrgb : i;   // up to kShowPq
        if (encoding == kShowPq && !ten_bits) continue;
        PipelineDesc pd;
        pd.name = i == kFogOver ? "the fog over the scene" : shows ? "the final picture" : i == kDown || i == kJoin ? "bloom, down" : i == kSoft ? "the soft picture" : "bloom, blur";
        pd.layout = shows ? show_pipe_layout_ : bloom_pipe_layout_;
        pd.vs = vs;
        pd.fs = shows ? show : i == kDown || i == kJoin ? down : i == kSoft || i == kSoftOn ? soft : blur;
        if (i == kJoin || i == kBlurJoin) pd.blend = &larger;
        if (i == kSoftOn) pd.blend = &added;
        if (i == kFogOver) pd.blend = &over;
        pd.projected = i == kFogOver;
        pd.plain = i >= kPlainSrgb;
        pd.color = encoding <= kShowPq ? kFormats[encoding] : i == kSoftOn || i == kFogOver ? kSceneFormat : bloom_format_;
        pipes_[i] = make_pipeline(d_, pd);
        ok = pipes_[i] != VK_NULL_HANDLE;
    }
    for (uint32_t i = 0; i < std::size(sharpen_) && ok; ++i) {
        if (i == kShowPq && !ten_bits) continue;
        PipelineDesc pd;
        pd.name = "sharpening";
        pd.layout = sharpen_pipe_layout_;
        pd.vs = vs;
        pd.fs = sharpen;
        pd.color = kFormats[i];
        sharpen_[i] = make_pipeline(d_, pd);
        ok = sharpen_[i] != VK_NULL_HANDLE;
    }
    if (ok) ok = (meter_ = create_pipeline(d_, meter_pipe_layout_, meter, "the exposure")) != VK_NULL_HANDLE;
    for (VkShaderModule* m : {&vs, &show, &down, &blur, &soft, &meter, &sharpen}) drop(d_, *m);
    if (ok && spot_layout_) {
        spot_ = create_pipeline(d_, spot_layout_, LocalModule(d_, kFinalSpotComp, sizeof kFinalSpotComp), "the light at the target");
        ok = spot_ != VK_NULL_HANDLE;
    }
    return ok;
}

// What was made stays, above all the layout: the order for the other pipeline can still be open, and it uses it.
void Final::try_again() { grid_failed_ = false; }

void Final::shutdown(const Shared& shared) {
    if (!d_) return;
    for (VkPipeline& p : pipes_) drop(d_, p);
    for (VkPipeline& p : sharpen_) drop(d_, p);
    drop(d_, meter_);
    drop(d_, spot_);
    drop(d_, spot_layout_);
    for (auto& b : spot_data_) {
        if (b) shared.dev->destroy_buffer(b);
        b = {};
    }
    for (VkPipeline& p : grid_pipes_) drop(d_, p);
    for (VkPipelineLayout* l : {&meter_pipe_layout_, &bloom_pipe_layout_, &show_pipe_layout_, &grid_pipe_layout_, &sharpen_pipe_layout_}) drop(d_, *l);
    drop(d_, sampler_);
    for (SlotSets* s : {&meter_sets_, &bloom_sets_, &show_sets_, &fog_sets_, &open_sets_, &bend_sets_, &grid_sets_, &sharpen_sets_}) s->shutdown(d_);
    for (VkDescriptorSetLayout* l : {&meter_layout_, &bloom_layout_, &show_layout_, &grid_layout_, &sharpen_layout_}) drop(d_, *l);
    for (auto* buffers : {&uniforms_, &fog_uniforms_, &open_uniforms_, &bend_uniforms_})
        for (gfx::Buffer& b : *buffers) {
            if (b) shared.dev->destroy_buffer(b);
            b = {};
        }
    for (gfx::Buffer& b : read_) {
        if (b) shared.dev->destroy_buffer(b);
        b = {};
    }
    std::fill(std::begin(reads_), std::end(reads_), false);
    for (gfx::Buffer& b : fog_numbers_) {
        if (b) shared.dev->destroy_buffer(b);
        b = {};
    }
    if (exposure_) shared.dev->destroy_buffer(exposure_);
    exposure_ = {};
    for (gfx::Image* i : {&picture_, &unsharp_, &fogged_, &soft_[0], &soft_[1], &grid_[0], &grid_[1], &no_cube_, &no_block_}) {
        if (*i) shared.dev->destroy_image(*i);
        *i = {};
    }
    for (auto& level : bloom_)
        for (gfx::Image& i : level) {
            if (i) shared.dev->destroy_image(i);
            i = {};
        }
    cleared_ = grid_failed_ = false;
    no_picture_ = no_unsharp_ = no_bloom_ = no_soft_ = no_fogged_ = {};
    d_ = VK_NULL_HANDLE;
}

bool Final::sizes(const Context& c, const Shared& shared, gfx::Image& i, NotMade& none, VkFormat format, const char* name) {
    if (i && i.format == format && i.extent.width == c.extent.width && i.extent.height == c.extent.height) return true;
    shared.retired->push(i, c.number);
    i = {};
    return !none.waits(c.number, c.extent) && none.note(make_image(*shared.dev, c.extent, format, name, &i), c.number, c.extent);
}

bool Final::bloom_sizes(const Context& c, const Shared& shared) {
    const bool as_drawn = c.scene->effects->glow_as_drawn;
    const VkExtent2D first = bloom_extent(c.extent, 0, as_drawn);
    if (bloom_[kLevels - 1][1] && bloom_[0][0].extent.width == first.width && bloom_[0][0].extent.height == first.height) return true;
    if (no_bloom_.waits(c.number, c.extent)) return false;
    for (auto& level : bloom_)       // all of them first: if something throws here, no pictures of two sizes count as a set
        for (gfx::Image& i : level) shared.retired->push(i, c.number);
    bool ok = true;
    for (uint32_t l = 0; l < kLevels; ++l)
        for (gfx::Image& i : bloom_[l]) ok = ok && make_image(*shared.dev, bloom_extent(c.extent, l, as_drawn), bloom_format_, "own bloom", &i);
    return no_bloom_.note(ok, c.number, c.extent);
}

// Stops for an EV100 in the game's units of light, by the settings of the place or of the people in it.
template<class E> static float stops_of(const E& e, float ev) {
    return std::clamp(ev * e.slope + e.bias, std::min(e.min_ev, e.max_ev), std::max(e.min_ev, e.max_ev)) + e.offset;
}
// The exposure for them. unit: log2 of what the scene has where the game's has 1.
static float from_ev(const Exposure& e, float ev, float unit) { return kExposureAtZero * std::exp2(-(stops_of(e, ev) + unit)); }
static float lift_at(const std::vector<float>& lift, const Exposure& e, float ev) {
    if (lift.empty()) return 0;
    const float last = static_cast<float>(lift.size() - 1);
    const float x = std::clamp((ev - e.lift_from) / std::max(e.lift_to - e.lift_from, 1e-3f) * (last + 1) - 0.5f, 0.0f, last);
    const size_t i = static_cast<size_t>(x), j = std::min(i + 1, lift.size() - 1);
    return lift[i] + (lift[j] - lift[i]) * (x - static_cast<float>(i));
}
// The eye comes nearer to a new brightness by a share of the distance, and by this at least, so that it arrives: the game goes 0.005 stops in a
// frame, and has 30 of them in a second.
constexpr float kLeastStops = 0.15f;                   // in a second
static float share_of(float speed, double dt) { return 1.0f - std::exp(-static_cast<float>(dt) * std::max(speed, 0.0f)); }

static float light_at_target(const Light& l, const Exposure& e) {
    const float share = e.alternate_probe ? e.visibility_floor : 1.0f;
    float sum = 0;
    constexpr float kWeight[3] = {0.2627f, 0.6780f, 0.0593f};   // of the scene's colours, BT.2020
    const float sun = share * std::max(l.sun_direction[1], 0.0f);
    for (int i = 0; i < 3; ++i)
        sum += kWeight[i] * (l.sun_color[i] * sun + l.sky_color[i] * l.up_weights[0] + l.ground_color[i] * l.up_weights[1]);
    return sum;
}

// The exposure with which our eye begins when it begins later than the game's, and the seconds of the game's clock since. After a picture that ours did not
// draw, and also where ours measured in another way in between.
const Exposure* Final::began(const Effects& effects, double& since) const {
    const Exposure& e = effects.exposure;
    const Exposure* b = effects.eye_began.get();
    if (!b || !b->automatic || !b->by_light || b->slope == 0.0f || !(b->clock >= 0) || !(e.clock >= b->clock)) return nullptr;
    since = e.clock - b->clock;
    return b;
}

// The exposure when it needs no look at the picture, else 0. Sets c.people with it.
float Final::known_exposure(Context& c, const Effects& effects, double dt) {
    const Exposure& e = effects.exposure;
    c.people = 1;
    if (!e.automatic || e.slope == 0.0f) {
        if (e.automatic && e.people.on && e.people.slope == 0.0f) c.people = std::exp2(stops_of(e, 0) - stops_of(e.people, 0));
        now_.measured = Measured::Nothing;                  // whatever comes after it starts anew
        return e.automatic ? from_ev(e, 0, std::log2(light_scale(c.scene->light))) : std::max(e.fixed, 1e-9f);
    }
    const Light* l = e.by_light ? c.scene->light.get() : nullptr;
    if (!l) return 0;
    // As in the spot shader, a fixed target specifies the sun share even without a usable map.
    const float sum = light_at_target(*l, e);
    // Without a spot dispatch, zero at a fixed target cannot distinguish a black room
    // from a missing probe. Measure the picture in that case.
    if (!(sum >= 0 && sum < 1e9f) || (sum <= kDarkTarget && e.alternate_probe)) return 0;
    // Black is the lowest, and the light is cut down to a step of the game's meter, as in shaders/final_spot.comp.
    const auto measured = [](const Exposure& x, float light) {
        const float span = std::max(x.lift_to - x.lift_from, 1e-3f);
        return x.lift_from + span / 254 * std::floor(std::clamp((std::log2(std::max(0.18f / 3.14159265f * light, 1e-30f)) + 3 - x.lift_from) * (254 / span), 0.0f, 254.0f));
    };
    const float ev = measured(e, sum);
    double since = 0;
    if (const Exposure* b = now_.measured != Measured::Light ? began(effects, since) : nullptr) {
        const float light = light_at_target(*l, *b);
        if (light >= 0 && light < 1e9f && (light > kDarkTarget || !b->alternate_probe)) {   // as above
            const float then = measured(*b, light);
            now_.ev = then - lift_at(b->lift, *b, then);
            now_.ev_people = then - lift_at(b->people.lift, *b, then);
            now_.measured = Measured::Light;
            dt = since;
        }
    }
    const auto adapt = [&](float& now, float to) {
        const float way = to - now, share = share_of(way > 0 ? e.brighter_speed : e.darker_speed, dt);
        const float step = std::max(std::abs(way) * share, std::min(share, kLeastStops * static_cast<float>(dt)));
        now = now_.measured != Measured::Light || step >= std::abs(way) ? to : now + std::copysign(step, way);
    };
    adapt(now_.ev, ev - lift_at(e.lift, e, ev));
    goes_to_ = from_ev(e, ev - lift_at(e.lift, e, ev), std::log2(light_scale(c.scene->light)));
    adapt(now_.ev_people, ev - lift_at(e.people.lift, e, ev));
    now_.measured = Measured::Light;
    if (e.people.on) c.people = std::exp2(stops_of(e, now_.ev) - stops_of(e.people, now_.ev_people));
    return from_ev(e, now_.ev, std::log2(light_scale(c.scene->light)));
}

void Final::meter(Context& c, const Exposure& e, VkImageView scene, double dt, const Lighting* spot, bool hold, bool first) {
    const auto kind = spot ? Measured::Spot : Measured::Picture;
    const bool anew = now_.measured != kind;
    now_.measured = kind;
    const VkDescriptorSet set = meter_sets_[c.slot + (first ? kSlots : 0)];
    if (spot) write_set(d_, set, VK_NULL_HANDLE, {}, 1, exposure_.buffer);
    else write_set(d_, set, sampler_, {scene}, 1, exposure_.buffer);
    MeterPush p = {};
    p.area[0] = static_cast<float>(c.area.extent.width) / static_cast<float>(c.extent.width);
    p.area[1] = static_cast<float>(c.area.extent.height) / static_cast<float>(c.extent.height);
    p.low = std::clamp(e.low, 0.0f, 0.99f);
    p.high = std::clamp(e.high, p.low + 0.01f, 1.0f);
    p.slope = e.slope;
    p.bias = e.bias;
    p.offset = e.offset;
    p.above = std::log2(std::max(e.target, 1e-3f) / 0.18f);
    p.min_ev = std::min(e.min_ev, e.max_ev);
    p.max_ev = std::max(e.min_ev, e.max_ev);
    p.unit = std::log2(light_scale(c.scene->light));
    p.up = share_of(e.brighter_speed, dt);
    p.down = share_of(e.darker_speed, dt);
    p.least = kLeastStops * static_cast<float>(dt);
    p.anew = anew ? 1.0f : hold ? -1.0f : 0.0f;
    const auto people = [&](const auto& s) {
        const float v[] = {s.slope, s.bias, s.offset, std::min(s.min_ev, s.max_ev), std::max(s.min_ev, s.max_ev)};
        std::copy(std::begin(v), std::end(v), p.people);
    };
    if (e.people.on) people(e.people);
    else people(e);
    limit_of(p.limit, c.area.extent, c.extent);
    // The scene is ready for fragment shaders only, and the frame before this one may still read the exposure.
    memory_barrier(c.cb, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                   VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                   VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    const auto layout = spot ? spot_layout_ : meter_pipe_layout_;
    const VkDescriptorSet sets[] = {set, spot ? spot->meter_set(c) : VK_NULL_HANDLE};
    vkCmdBindPipeline(c.cb, VK_PIPELINE_BIND_POINT_COMPUTE, spot ? spot_ : meter_);
    vkCmdBindDescriptorSets(c.cb, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, spot ? 2 : 1, sets, 0, nullptr);
    vkCmdPushConstants(c.cb, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof p, &p);
    vkCmdDispatch(c.cb, 1, 1, 1);
    memory_barrier(c.cb, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                   VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                   VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
}

void Final::small_draw(const Context& c, uint32_t index, Pipe pipe, const gfx::Image& to, VkExtent2D area, VkImageView from, VkImageView smaller, const void* push,
                       uint32_t bytes) {
    const VkDescriptorSet set = bloom_sets_[c.slot * kSmallDraws + index];
    write_set(d_, set, sampler_, {from, smaller}, 2, exposure_.buffer);
    pass_begin(c.cb, to, area, pipe == kJoin || pipe == kBlurJoin || pipe == kSoftOn);
    vkCmdBindPipeline(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipes_[pipe]);
    vkCmdBindDescriptorSets(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, bloom_pipe_layout_, 0, 1, &set, 0, nullptr);
    vkCmdPushConstants(c.cb, bloom_pipe_layout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, bytes, push);
    vkCmdDraw(c.cb, 3, 1, 0, 0);
    pass_end(c.cb, to);
}

// A cell has 32 of the pixels that the game draws, before its upscaler. On a TV it draws 720 lines, so a cell is 1 / 22.5 of the picture's height.
// (In the hand it draws 540 lines and a cell is 1 / 16.9. Ours looks as on a TV.)
constexpr uint32_t kCellsAcross = 64, kCellsDown = 32, kCellsHigh = 32;   // of the contrast grid

// False: it is not there, or not yet.
bool Final::contrast_ready(const Shared& shared) {
    if (grid_failed_ || (grid_pipes_[0] && grid_pipes_[1] && grid_pipes_[2])) return !grid_failed_;
    bool ok = true, waits = false;
    if (!grid_pipe_layout_) {
        if (!grid_layout_)
            grid_layout_ = make_set_layout(d_, {{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
                                                {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
                                                // The first pass only: the fog.
                                                {2, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
                                                {3, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
                                                {4, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}});
        grid_sets_.shutdown(d_);          // of an earlier try
        const VkPushConstantRange range = {VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(GridPush)};
        ok = grid_layout_ && grid_sets_.init(d_, grid_layout_, {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 3}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1}, {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1}}, kGridSteps * kSlots);
        if (ok) grid_pipe_layout_ = make_pipeline_layout(d_, {grid_layout_}, &range);
        ok = ok && grid_pipe_layout_;
    }
    for (uint32_t i = 0; i < 2 && ok; ++i) {
        if (grid_[i]) continue;
        gfx::ImageDesc id;
        id.type = VK_IMAGE_TYPE_3D;
        id.width = kCellsAcross;
        id.height = kCellsDown;
        id.depth = kCellsHigh;
        id.format = VK_FORMAT_R16G16B16A16_SFLOAT;      // two would do, but only this one can be written to on every device
        id.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        id.name = "own contrast grid";
        const VkResult made = shared.dev->create_image(id, &grid_[i]);
        no_memory(made);                  // then try_again comes
        ok = made == VK_SUCCESS;
        if (!ok) grid_[i] = {};
    }
    for (uint32_t i = 0; i < kGridSteps && ok; ++i) {
        if (grid_pipes_[i]) continue;
        bool later = false;
        grid_pipes_[i] = order(d_, i == 2 ? "contrast fall" : i ? "contrast blur" : "contrast", [d = d_, layout = grid_pipe_layout_, i] {
            VkShaderModule m = i == 2 ? make_module(d, kFinalGridFallComp, sizeof kFinalGridFallComp)
                               : i ? make_module(d, kFinalGridBlurComp, sizeof kFinalGridBlurComp) : make_module(d, kFinalGridComp, sizeof kFinalGridComp);
            const VkPipeline made = create_pipeline(d, layout, m, i == 2 ? "local contrast, fall" : i ? "local contrast, blur" : "local contrast");
            drop(d, m);
            return made;
        }, later);
        waits = waits || later;
        ok = later || grid_pipes_[i];
    }
    grid_failed_ = !ok;
    if (!ok) NXLOG_E("own", "no local contrast: its grid could not be made");
    return ok && !waits;
}

void Final::ahead(const Shared& shared) { (void)contrast_ready(shared); }

bool Final::contrast_grid(Context& c, const Shared& shared, VkImageView scene, VkImageView depth) {
    if (!contrast_ready(shared)) return false;
    const float cell = std::max(static_cast<float>(c.extent.height) / 22.5f, static_cast<float>(c.extent.width) / kCellsAcross);
    const float across = static_cast<float>(c.extent.width) / cell, down = static_cast<float>(c.extent.height) / cell;   // cells
    GridPush p = {};
    p.cell[0] = 1 / across;
    p.cell[1] = 1 / down;
    limit_of(p.limit, c.area.extent, c.extent);
    p.unit = std::log2(light_scale(c.scene->light));
    c.contrast.cells[0] = across / kCellsAcross;
    c.contrast.cells[1] = down / kCellsDown;
    const auto change = [&](const gfx::Image& i, bool write) {
        image_barrier(c.cb, i.image, VK_IMAGE_ASPECT_COLOR_BIT, write ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL,
                      write ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, write ? kReaders : VkPipelineStageFlags2{VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT},
                      write ? VkAccessFlags2{0} : VkAccessFlags2{VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT}, write ? VkPipelineStageFlags2{VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT} : kReaders,
                      write ? VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT : VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    };
    // The scene is ready for fragment shaders only.
    memory_barrier(c.cb, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                   VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    const FallPush fall = {c.scene->effects->exposure.bright_contrast};
    for (uint32_t i = 0; i < kGridSteps; ++i) {                      // the points, the softening, and where the curve would fall
        const gfx::Image& to = grid_[i & 1];
        const VkDescriptorSet set = grid_sets_[kGridSteps * c.slot + i];
        write_image(d_, set, 0, sampler_, i ? grid_[i - 1].view : scene);
        write_image(d_, set, 1, VK_NULL_HANDLE, to.view, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE);
        if (!i) {
            const VkDescriptorBufferInfo bi = {fog_uniforms_[c.slot].buffer, 0, sizeof(FinalUniforms)};
            const VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 2, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &bi, nullptr};
            vkUpdateDescriptorSets(d_, 1, &w, 0, nullptr);
            write_image(d_, set, 3, sampler_, depth ? depth : scene);
            write_image(d_, set, 4, sampler_, c.fog_place ? c.fog_place : no_cube_.view);
        }
        change(to, true);
        vkCmdBindPipeline(c.cb, VK_PIPELINE_BIND_POINT_COMPUTE, grid_pipes_[i]);
        vkCmdBindDescriptorSets(c.cb, VK_PIPELINE_BIND_POINT_COMPUTE, grid_pipe_layout_, 0, 1, &set, 0, nullptr);
        vkCmdPushConstants(c.cb, grid_pipe_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, i == 2 ? sizeof fall : sizeof p, i == 2 ? static_cast<const void*>(&fall) : &p);
        if (i == 1) vkCmdDispatch(c.cb, kCellsAcross / 8, kCellsDown / 8, kCellsHigh / 4);
        else vkCmdDispatch(c.cb, kCellsAcross, kCellsDown, 1);         // the cells beyond the picture become empty
        change(to, false);
    }
    return true;
}

bool Final::wants_soft_glow(const FrameScene& scene) { return scene.effects && scene.effects->soft_glow.amount > 0.0f; }

// On a TV the game draws 720 lines and makes the glow at half of that. Its reach is a number of points, so the small picture has 360 lines here at any size,
// and with Effects::glow_as_drawn half of those that the scene has.
void Final::soft_glow(const Context& c, const Shared& shared, const gfx::Image& scene) {
    if (!wants_soft_glow(*c.scene) || !c.area.extent.width || !c.area.extent.height) return;
    const uint32_t lines = c.scene->effects->glow_as_drawn ? std::max(c.extent.height / 2, 1u) : 360;
    const float shape = static_cast<float>(c.extent.width) / static_cast<float>(c.extent.height);
    const VkExtent2D small = {std::clamp(static_cast<uint32_t>(std::lround(static_cast<float>(lines) * shape)), 1u, 4096u), lines};
    if (!soft_[1] || soft_[0].extent.width != small.width || soft_[0].extent.height != small.height) {
        if (no_soft_.waits(c.number, small)) return;
        for (gfx::Image& i : soft_) shared.retired->push(i, c.number);
        bool ok = true;
        for (gfx::Image& i : soft_) ok = ok && make_image(*shared.dev, small, bloom_format_, "own soft glow", &i);
        if (!no_soft_.note(ok, c.number, small)) return;
    }
    const auto part = [](uint32_t of, uint32_t area, uint32_t whole) { return std::min(static_cast<uint32_t>((uint64_t{of} * area + whole - 1) / whole), of); };
    const VkExtent2D area = {part(small.width, c.area.extent.width, c.extent.width), part(small.height, c.area.extent.height, c.extent.height)};
    const SoftGlow& glow = c.scene->effects->soft_glow;
    SoftPush p = {};
    p.contrast = std::max(glow.contrast, 1e-3f);
    p.exposure = known_ > 0 ? known_ : 0.0f;
    // Every point of the scene counts: a bright one that is left out in one frame and not in the next would flicker. A read between four points is their mean,
    // which fits an even number of lines for each of the small picture.
    const float pairs = 0.5f * static_cast<float>(c.extent.height) / static_cast<float>(lines);
    p.taps = std::clamp(static_cast<int32_t>(std::abs(pairs - std::round(pairs)) < 1e-3f ? std::round(pairs) : std::ceil(2 * pairs - 1e-3f)), 1, 8);
    p.step[0] = 1.0f / static_cast<float>(small.width);
    p.step[1] = 1.0f / static_cast<float>(small.height);
    limit_of(p.limit, c.area.extent, c.extent);
    small_draw(c, kBloomDraws, kSoft, soft_[0], area, scene.view, scene.view, &p, sizeof p);
    p.taps = 0;
    limit_of(p.limit, area, small);
    for (uint32_t vertical = 0; vertical < 2; ++vertical) {
        p.step[0] = vertical ? 0.0f : 1.0f / static_cast<float>(small.width);
        p.step[1] = vertical ? 1.0f / static_cast<float>(small.height) : 0.0f;
        small_draw(c, kBloomDraws + 1 + vertical, kSoft, soft_[vertical ^ 1], area, soft_[vertical].view, soft_[vertical].view, &p, sizeof p);
    }
    p.amount = glow.amount;
    small_draw(c, kBloomDraws + 3, kSoftOn, scene, c.area.extent, soft_[0].view, soft_[0].view, &p, sizeof p);
}

void Final::bloom(Context& c, const Effects& e, VkImageView scene, VkExtent2D size, VkExtent2D filled, float exposure) {
    uint32_t n = 0;   // draws so far
    const auto draw = [&](Pipe pipe, const gfx::Image& to, VkExtent2D area, VkImageView from, VkImageView smaller, const auto& push) {
        small_draw(c, n++, pipe, to, area, from, smaller, &push, sizeof push);
    };
    const auto area = [&](uint32_t l) { return bloom_area(c.extent, c.area.extent, l, e.glow_as_drawn); };
    const auto extent = [&](uint32_t l) { return bloom_extent(c.extent, l, e.glow_as_drawn); };
    const auto reads = [](DownPush& p, VkExtent2D from, VkExtent2D to, double off) {
        const Reads across = reads_of(from.width, to.width, off), down = reads_of(from.height, to.height, off);
        p.part[0] = across.part;
        p.part[1] = down.part;
        p.reads[0] = across.count;
        p.reads[1] = down.count;
    };
    for (uint32_t l = 0; l < kLevels; ++l) {
        DownPush p = {};
        p.bright[0] = -1.0f;
        if (l == 0) {
            const float threshold = std::max(e.bloom.threshold * e.tone.white, 0.0f);
            const float knee = std::max(threshold * std::clamp(e.bloom.knee, 0.0f, 1.0f), 1e-4f);   // a wider one would make black glow
            p.bright[0] = threshold;
            p.bright[1] = std::max(threshold - knee, 0.0f);
            p.bright[2] = 2.0f * knee;
            p.bright[3] = 0.25f / knee;
            p.exposure = exposure > 0 ? exposure : 1.0f;
            p.automatic = exposure > 0 ? 0.0f : 1.0f;
            const VkExtent2D taken = bloom_part(c.extent, c.extent, e.glow_as_drawn);
            if (taken.height != size.height || taken.width != size.width) reads(p, size, taken, 1);   // fewer points than it takes: each is taken more than once
        } else {
            reads(p, extent(l - 1), extent(l), 0.01);   // two for an odd size: one would leave out every other point in the middle
        }
        limit_of(p.limit, l ? area(l - 1) : filled, l ? extent(l - 1) : size);
        const VkImageView from = l ? bloom_[l - 1][0].view : scene;
        draw(kDown, bloom_[l][0], area(l), from, from, p);
    }
    // From the smallest level up. Two levels are joined by the larger value of each colour, not by their sum, and so are a level and its blur: a wide
    // bright place glows no more than a small one, and a small one keeps its middle.
    for (uint32_t l = kLevels; l-- > 0;) {
        const VkExtent2D whole = extent(l);
        const bool join = l + 1 < kLevels;                    // the smallest level is only blurred
        if (join) {
            DownPush p = {};
            p.bright[0] = -1.0f;
            limit_of(p.limit, area(l + 1), extent(l + 1));
            draw(kJoin, bloom_[l][0], area(l), bloom_[l + 1][0].view, bloom_[l + 1][0].view, p);
        }
        for (uint32_t vertical = 0; vertical < 2; ++vertical) {
            const VkImageView from = bloom_[l][vertical].view;
            BlurPush p = {};
            if (vertical) p.step[1] = 1.0f / static_cast<float>(whole.height);
            else p.step[0] = 1.0f / static_cast<float>(whole.width);
            limit_of(p.limit, area(l), whole);
            draw(join && vertical ? kBlurJoin : kBlur, bloom_[l][vertical ^ 1], area(l), from, from, p);
        }
    }
}

namespace {
bool has_contrast(const Effects* e) { return e && e->exposure.automatic && std::abs(e->exposure.bright_contrast - 1) > 0.001f; }
}  // namespace
bool Final::wants_contrast(const FrameScene& scene) { return has_contrast(scene.effects.get()); }

bool Final::wants_depth(const FrameScene& scene) {
    const Effects* e = scene.effects.get();
    return e && (e->fog.on() || e->height_fog.on() || e->haze.amount != 0 || (e->rim.amount > 0 && (e->rim.of_picture || e->sky.ramp.size() > 1)));
}

void Final::neighbourhood(Context& c, const Shared& shared, VkImageView scene, VkImageView depth) {
    const Effects& e = *c.scene->effects;
    if (!has_contrast(&e) || c.contrast.grid) return;
    FinalUniforms u = {};                                    // the grid reads the fog's part. fogged writes all of it again
    if (depth) fog(e, c, air_, depth, u);
    const gfx::Buffer& b = fog_uniforms_[c.slot];
    std::memcpy(b.mapped, &u, sizeof u);
    shared.dev->flush_buffer(b);
    if (metered_) shown_into(c, b.buffer, offsetof(FinalUniforms, air) + offsetof(FogNumbers, shown));
    if (!contrast_grid(c, shared, scene, depth)) return;
    c.contrast.grid = grid_[0].view;
    c.contrast.exposure = exposure_.buffer;
    c.contrast.look[0] = e.exposure.bright_contrast;
    c.contrast.look[1] = e.exposure.offset;
    c.contrast.look[2] = std::log2(light_scale(c.scene->light));
    c.contrast.look[3] = 1;
}

namespace {
// The local contrast for final.frag. Its bindings 9 and 14 go with it.
void press(const Context& c, FinalUniforms& u) {
    std::copy(std::begin(c.contrast.look), std::end(c.contrast.look), u.contrast);
    if (c.surface_image) u.contrast[3] = 2.0f;
    std::copy(std::begin(c.contrast.cells), std::end(c.contrast.cells), u.contrast_cells);
}
}  // namespace

// fogged_ in the size of the scene. False: no memory for it.
bool Final::second_picture(const Context& c, const Shared& shared) {
    if (!fogged_ || fogged_.extent.width != c.extent.width || fogged_.extent.height != c.extent.height) {
        if (no_fogged_.waits(c.number, c.extent)) return false;
        shared.retired->push(fogged_, c.number);
        fogged_ = {};
        if (!no_fogged_.note(make_image(*shared.dev, c.extent, kFormats[kShowLinear], "own fogged scene", &fogged_, VK_IMAGE_USAGE_TRANSFER_SRC_BIT), c.number, c.extent)) return false;
    }
    fogged_used_ = c.number;
    return true;
}

const gfx::Image* Final::fogged(Context& c, const Shared& shared, const gfx::Image& picture, VkImageView depth) {
    // Fog is a share of the scene's light and light of its own, and is blended onto the scene. Not where the mix gets another saturation, local
    // contrast comes between the two fogs, or hot air shifts what is seen in the same step: that needs the light itself, and a second picture. So does an eye that is
    // used to so little light that the 0.0001 of fog_saturate shows: the fog by distance takes colour out of what is behind it too. Without memory for
    // that picture this fog is blended all the same.
    const float least = air_.shown[2] * (known_ > 0 ? known_ : by_spot_ ? read_exposure_ : 0);
    dark_eye_ = air_.away[3] != 0 && least > (dark_eye_ ? 0.7e-3f : 1e-3f);      // about one step of 255 in a colour's weakest channel
    const bool blends = depth && !has_contrast(c.scene->effects.get()) && (c.scene->effects->haze.amount == 0 || c.bends_later) && (air_.away[3] == 0 || air_.far_look[2] == 1) && (!air_.kind[0] || air_.height_look[0] == 1);
    bool over = blends && !dark_eye_;
    if (!over && !second_picture(c, shared)) {
        if (!blends) return nullptr;
        over = true;
    }
    const VkImageView scene = over ? depth : picture.view;      // what is drawn to cannot be bound, also where nothing reads it
    FinalUniforms u = {};
    const Effects& e = *c.scene->effects;
    if (depth) fog(e, c, air_, depth, u);
    neighbourhood(c, shared, scene, depth);
    const bool contrast = c.contrast.grid;
    if (metered_ && !contrast) shown_into(c, fog_uniforms_[c.slot].buffer, offsetof(FinalUniforms, air) + offsetof(FogNumbers, shown));   // else it is there
    if (contrast) {
        press(c, u);
        u.mode[2] = !(known_ > 0);
        u.range[2] = known_ > 0 ? known_ : 1.0f;
    }
    const gfx::Buffer& b = fog_uniforms_[c.slot];
    std::memcpy(b.mapped, &u, sizeof u);
    shared.dev->flush_buffer(b);
    const VkDescriptorSet set = fog_sets_[c.slot];
    write_set(d_, set, sampler_, {scene, scene, scene}, 4, exposure_.buffer);
    const VkDescriptorBufferInfo bi = {b.buffer, 0, sizeof u};
    const VkDescriptorImageInfo di = {sampler_, depth ? depth : scene, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    const VkWriteDescriptorSet w[2] = {{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 3, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &bi, nullptr},
                                       {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 5, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &di, nullptr, nullptr}};
    vkUpdateDescriptorSets(d_, 2, w, 0, nullptr);
    write_light(d_, set, sampler_, c, scene, c.fog_place ? c.fog_place : no_cube_.view);
    for (const uint32_t binding : {10, 11}) write_image(d_, set, binding, sampler_, scene);
    write_image(d_, set, 12, sampler_, u.air.kind[3] ? c.ground_depth : scene);
    write_image(d_, set, 9, sampler_, contrast ? c.contrast.grid : no_block_.view);
    write_image(d_, set, 14, sampler_, contrast && c.surface_image ? c.surface_image : scene);
    if (over && u.air.away[3] == 0 && !u.air.kind[0] && !(u.rim[0] > 0)) return &picture;   // only hot air, and that comes later
    const gfx::Image& to = over ? picture : fogged_;
    c.contrast.in_scene = contrast;
    pass_begin(c.cb, to, c.extent, over);
    vkCmdBindPipeline(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipes_[over ? kFogOver : kShowLinear]);
    vkCmdBindDescriptorSets(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, show_pipe_layout_, 0, 1, &set, 0, nullptr);
    constexpr uint32_t only_fog = 2;
    vkCmdPushConstants(c.cb, show_pipe_layout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof only_fog, &only_fog);
    vkCmdDraw(c.cb, 3, 1, 0, 0);
    pass_end(c.cb, to);
    return &to;
}

const gfx::Image* Final::bent(Context& c, const Shared& shared, const gfx::Image& picture, const gfx::Image& other, VkImageView depth) {
    const ViewRays r = view_rays(*c.uniforms);
    const bool back = fogged_ && picture.image == fogged_.image;     // the fog took the second picture: then the first one is free
    if (!depth || !r.ok || (!back && !second_picture(c, shared))) return nullptr;
    const gfx::Image& to = back ? other : fogged_;
    FinalUniforms u = {};
    u.ray_up[3] = c.viewport.height < 0 ? 1.0f : 0.0f;
    hot_air(c.scene->effects->haze, c, r, u);
    const gfx::Buffer& b = bend_uniforms_[c.slot];
    std::memcpy(b.mapped, &u, sizeof u);
    shared.dev->flush_buffer(b);
    const VkDescriptorSet set = bend_sets_[c.slot];
    write_set(d_, set, sampler_, {picture.view, picture.view, picture.view}, 4, exposure_.buffer);
    const VkDescriptorBufferInfo bi = {b.buffer, 0, sizeof u};
    const VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 3, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &bi, nullptr};
    vkUpdateDescriptorSets(d_, 1, &w, 0, nullptr);
    for (const uint32_t binding : {10, 11, 12, 14}) write_image(d_, set, binding, sampler_, picture.view);
    write_image(d_, set, 5, sampler_, depth);
    write_light(d_, set, sampler_, c, picture.view, no_cube_.view);
    write_image(d_, set, 9, sampler_, no_block_.view);
    pass_begin(c.cb, to, c.extent, false);
    vkCmdBindPipeline(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipes_[kShowLinear]);
    vkCmdBindDescriptorSets(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, show_pipe_layout_, 0, 1, &set, 0, nullptr);
    constexpr uint32_t only_air = 4;
    vkCmdPushConstants(c.cb, show_pipe_layout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof only_air, &only_air);
    vkCmdDraw(c.cb, 3, 1, 0, 0);
    pass_end(c.cb, to);
    return &to;
}

void Final::openings(Context& c, const Shared& shared, const gfx::Image& picture, VkImageView depth) {
    if (!c.rim[0] || !depth) return;
    FinalUniforms u = {};
    fog(*c.scene->effects, c, air_, depth, u);
    const gfx::Buffer& b = open_uniforms_[c.slot];
    std::memcpy(b.mapped, &u, sizeof u);
    shared.dev->flush_buffer(b);
    if (metered_) shown_into(c, b.buffer, offsetof(FinalUniforms, air) + offsetof(FogNumbers, shown));
    const VkDescriptorSet set = open_sets_[c.slot];
    write_set(d_, set, sampler_, {depth, depth, depth}, 4, exposure_.buffer);     // the picture is drawn to
    const VkDescriptorBufferInfo bi = {b.buffer, 0, sizeof u};
    const VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 3, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &bi, nullptr};
    vkUpdateDescriptorSets(d_, 1, &w, 0, nullptr);
    for (const uint32_t binding : {5, 10, 11, 14}) write_image(d_, set, binding, sampler_, depth);
    write_light(d_, set, sampler_, c, depth, c.fog_place ? c.fog_place : no_cube_.view);
    write_image(d_, set, 12, sampler_, u.air.kind[3] ? c.ground_depth : depth);
    write_image(d_, set, 9, sampler_, no_block_.view);
    pass_begin(c.cb, picture, c.extent, true);
    vkCmdBindPipeline(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipes_[kFogOver]);
    vkCmdBindDescriptorSets(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, show_pipe_layout_, 0, 1, &set, 0, nullptr);
    constexpr uint32_t only_light = 3;
    vkCmdPushConstants(c.cb, show_pipe_layout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof only_light, &only_light);
    vkCmdDraw(c.cb, 3, 1, 0, 0);
    pass_end(c.cb, picture);
}

// One of the two exposures of the buffer over the other.
void Final::copy_exposure(VkCommandBuffer cb, VkDeviceSize from, VkDeviceSize to) {
    constexpr VkPipelineStageFlags2 kShaders = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
    constexpr VkAccessFlags2 kCopies = VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT;
    memory_barrier(cb, kShaders | VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
                   VK_PIPELINE_STAGE_2_TRANSFER_BIT, kCopies);
    const VkBufferCopy region = {from, to, kExposureBytes};
    vkCmdCopyBuffer(cb, exposure_.buffer, exposure_.buffer, 1, &region);
    memory_barrier(cb, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, kShaders,
                   VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
}

void Final::tell_eye(const Eye& e, const char* when) {
    NXLOG_D("own", "eye, measured in frame %llu, %s: EV %.3f, the eye at EV %.3f, exposure %.6f", static_cast<unsigned long long>(e.frame), when, e.measured, e.at, e.exposure);
}

void Final::prepare(Context& c, const Shared& shared) {
    if (open_) {
        if (metered_) copy_exposure(c.cb, kExposureBytes, 0);
        now_ = before_;
    }
    if (!cleared_) {
        // After discard an earlier frame can still be at it.
        memory_barrier(c.cb, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                       VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        for (const gfx::Image* i : {&no_cube_, &no_block_}) {
            constexpr VkClearColorValue kBlack = {};
            const VkImageSubresourceRange whole = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, i == &no_cube_ ? 6u : 1u};
            image_barrier(c.cb, i->image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                          VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, whole.layerCount);
            vkCmdClearColorImage(c.cb, i->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &kBlack, 1, &whole);
            image_barrier(c.cb, i->image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                          VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, whole.layerCount);
        }
        vkCmdFillBuffer(c.cb, exposure_.buffer, 0, VK_WHOLE_SIZE, 0);
        memory_barrier(c.cb, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                       VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                       VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
        cleared_ = true;
        now_.measured = Measured::Nothing;
    }
    before_ = now_;
    open_ = true;
    const Effects* e = c.scene ? c.scene->effects.get() : nullptr;
    if (fogged_ && c.number - fogged_used_ > 600) shared.retired->push(fogged_, c.number);     // here, where scenes without fog come by too
    if (has_contrast(e)) (void)contrast_ready(shared);      // here, where a scene can still be left out without a loss
    if (std::exchange(reads_[c.slot], false)) {             // of this slot's last frame, which has finished
        shared.dev->invalidate_buffer(read_[c.slot]);
        const float* v = static_cast<const float*>(read_[c.slot].mapped);
        const float* at = asked_[c.slot];
        read_exposure_ = v[0];
        if (log_enabled(LogLevel::Debug)) {
            const Eye seen = {asked_in_[c.slot], v[8], v[1], v[0]};
            if (told_anew_ && seen.frame <= told_anew_ + 8 && seen.frame + 3 >= told_anew_) tell_eye(seen, seen.frame < told_anew_ ? "before" : "from the new start on");
            std::rotate(eyes_.begin(), eyes_.begin() + 1, eyes_.end());
            eyes_.back() = seen;
        }
        if ((std::abs(v[8] - told_[0]) > 0.5f || std::abs(v[6] - told_[1]) > 0.1f || std::abs(at[1] - told_[2]) > 5 || !told_at_) && c.number >= told_at_ + (told_at_ ? 30 : 0)) {
            NXLOG_I("own", "exposure by the light at %.2f %.2f %.2f: EV %.2f, sun %.2f (%s %.2f), light around %.5f; the eye at EV %.2f, exposure %.6f, people x %.3f",
                    at[0], at[1], at[2], v[8], v[6], at[4] ? "fixed" : "at least", at[3], v[7], v[1], v[0], v[3]);
            told_[0] = v[8];
            told_[1] = v[6];
            told_[2] = at[1];
            told_at_ = std::max<uint64_t>(c.number, 1);
        }
    }
    const auto now = clock_();
    since_ = std::chrono::duration<double>(now - now_.last).count();
    now_.last = now;
    const double clock = e ? e->exposure.clock : -1, went = clock - now_.clock;
    const bool summed = clock >= 0 && now_.clock >= 0 && went >= 0 && e->view == now_.view;   // else a later picture came first, or it is another clock
    now_.clock = clock;
    dt_ = summed ? went : e && e->exposure.step >= 0 ? e->exposure.step : since_ > kPause ? kPlainStep : std::min(since_, kLongStep);
    if (e && (e->view != now_.view || e->exposure.starts != now_.starts)) {
        NXLOG_D("own", "eye, drawn in frame %llu: starts anew, %s, starts %u to %u, step %.4f s, the game's began %.3f s before", static_cast<unsigned long long>(c.number),
                e->view != now_.view ? "another view" : "the game's mark", now_.starts, e->exposure.starts, dt_, e->eye_began && clock >= 0 && e->eye_began->clock >= 0 ? clock - e->eye_began->clock : 0.0);
        for (const Eye& i : eyes_)
            if (i.frame && i.frame + 3 >= c.number) tell_eye(i, "before");
        told_anew_ = c.number;
        now_.measured = Measured::Nothing;
        now_.waiting = -1;
        now_.provisional = false;
    }
    now_.starts = e ? e->exposure.starts : 0;
    now_.view = e ? e->view : 0;
    c.fog_buffer = VK_NULL_HANDLE;
    c.fog_place = VK_NULL_HANDLE;
    c.any_cube = no_cube_.view;
    const bool by_picture = e && e->rim.of_picture && e->rim.amount > 0;   // own_sky_rim.cpp reads the numbers also when they say that there is no fog
    if (c.scene && wants_depth(*c.scene)) {
        c.fog_place = place_light(shared, c);
        air_ = fog_numbers(*e, c, c.fog_place);
        if (air_.away[3] != 0 || air_.kind[0] || by_picture) {
            const gfx::Buffer& b = fog_numbers_[c.slot];
            std::memcpy(b.mapped, &air_, sizeof air_);
            shared.dev->flush_buffer(b);
            c.fog_buffer = b.buffer;
        }
    }
    by_spot_ = spot_ && c.area.extent.width && c.area.extent.height && e && e->exposure.automatic && e->exposure.by_light && e->exposure.spot &&
               e->exposure.slope != 0 && c.scene->light && std::max(e->exposure.lift.size(), e->exposure.people.lift.size()) <= kLift;
    c.people = 1;
    goes_to_ = 0;
    known_ = by_spot_ ? 0.0f : e ? known_exposure(c, *e, dt_) : 1.0f;
    dark_target_ = false;
    if (by_spot_ && e->exposure.alternate_probe) {
        const Light& l = *c.scene->light;
        // Parts choose their exposure binding now, before the spot pass. A black
        // cube is a reading. An absent one with no other light is not.
        if (now_.waiting >= 0) now_.waiting += std::min(since_, kWaitStep);
        const bool holding = now_.measured == Measured::Spot && !now_.provisional && now_.waiting < kHold;
        if (!(light_at_target(l, e->exposure) > kDarkTarget) && !(shared.cube(l.irradiance))) {
            dark_target_ = true;
            if (!holding) by_spot_ = false;
        }
    } else {
        now_.waiting = -1;
        now_.provisional = false;
    }
    c.exposure = known_;
    c.exposure_aim = goes_to_ > 0 ? goes_to_ : known_;
    if (c.fog_buffer && air_.kind[2] & kFogAsShown) {   // EV 0 until something was measured
        air_.shown[0] = known_ > 0 ? 100 * kExposureAtZero / (c.exposure_aim * light_scale(c.scene->light)) : 100.0f;
        const gfx::Buffer& b = fog_numbers_[c.slot];
        std::memcpy(static_cast<char*>(b.mapped) + offsetof(FogNumbers, shown), air_.shown, sizeof air_.shown);
        shared.dev->flush_buffer(b);
    }
    // The parts bind it in their prepare. The light at one place is measured before the first draw, so it holds this frame's then, also in the
    // first picture; the measure by the picture comes after the surfaces, and they have the last picture's: both as in the game.
    const bool previous = now_.measured == Measured::Picture || (dark_target_ && now_.measured == Measured::Spot);
    c.exposure_buffer = by_spot_ || (!(known_ > 0) && previous) ? exposure_.buffer : VK_NULL_HANDLE;
    c.exposure_later = !(known_ > 0) && !c.exposure_buffer ? exposure_.buffer : VK_NULL_HANDLE;
    prepared_ = true;
    metered_ = false;
    if (previous && !by_spot_) shown_into(c, c.fog_buffer, offsetof(FogNumbers, shown));   // for what is drawn before the measure
}

void Final::shown_into(const Context& c, VkBuffer to, VkDeviceSize at) {
    if (known_ > 0 || !to || !(air_.kind[2] & kFogAsShown)) return;
    constexpr VkPipelineStageFlags2 kShaders = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    memory_barrier(c.cb, kShaders | VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                   VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT);
    const VkBufferCopy one = {5 * sizeof(float), at, sizeof(float)};   // relative in shaders/final_exposure.glsl
    vkCmdCopyBuffer(c.cb, exposure_.buffer, to, 1, &one);
    memory_barrier(c.cb, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, kShaders, VK_ACCESS_2_UNIFORM_READ_BIT);
}

void Final::measure(Context& c, const Shared& shared, VkImageView scene) {
    if (!prepared_ || metered_ || known_ > 0 || (!scene && !by_spot_) || !c.area.extent.width || !c.area.extent.height) return;
    const Lighting* spot = nullptr;
    const bool fixed = dark_target_ || (by_spot_ && c.scene->effects->exposure.alternate_probe);
    const bool incomplete = fixed && (dark_target_ || shared.lighting->meter_incomplete(c));
    if (open_) copy_exposure(c.cb, 0, kExposureBytes);
    const bool history = now_.measured == Measured::Spot || (now_.waiting >= 0 && now_.measured == Measured::Picture);
    const bool hold = incomplete && history && !now_.provisional && now_.waiting < kHold;
    const auto place = c.scene->world && c.scene->world->pushes.place ? c.scene->world->pushes.place : now_.view;
    if (meter_place_ != place) {
        meter_place_ = place;
        warned_meter_ = false;
    }
    if (incomplete) {
        now_.waiting = std::max(now_.waiting, 0.0);
        now_.provisional = (!history || now_.provisional) && now_.waiting < kHold;
        if (now_.waiting >= kHold && !warned_meter_) {
            const char* cause = dark_target_ ? "no probe or usable sunlight or dome light" :
                                !c.scene->light->surroundings.fixed_read ? "room list unavailable" : "diffuse cube unavailable";
            NXLOG_W("own", "fixed meter incomplete after %.2f s (%s), adapting to %s", kHold, cause, by_spot_ ? "available light" : "the picture");
            warned_meter_ = true;
        }
    }
    // Remeasure every provisional frame and the first complete one. A
    // prolonged fallback instead carries adaptation across a change of source.
    if (now_.provisional) now_.measured = Measured::Nothing;
    else if (fixed && history && now_.waiting >= 0) now_.measured = by_spot_ ? Measured::Spot : Measured::Picture;
    if (!incomplete) {
        now_.waiting = -1;
        now_.provisional = false;
    }
    fixed_ += fixed;
    incomplete_ += incomplete;
    held_ += hold;
    provisional_ += now_.provisional;
    if (c.number == 1 || c.number % 300 == 0) {
        if (fixed_) NXLOG_I("own", "fixed meter: %u views, %u incomplete, %u held, %u provisional", fixed_, incomplete_, held_, provisional_);
        fixed_ = held_ = provisional_ = incomplete_ = 0;
    }
    const auto place_of = [&](const Exposure& settings, uint32_t at) {
        auto& b = spot_data_[at];
        auto& data = *static_cast<SpotData*>(b.mapped);
        std::copy_n(settings.position, 3, data.position);
        data.floor = settings.visibility_floor;
        data.fixed_sun = settings.alternate_probe;
        data.indoors = settings.indoors;
        const auto& people = settings.people.on ? settings.people.lift : settings.lift;
        data.count = static_cast<float>(settings.lift.size());
        data.count_people = static_cast<float>(people.size());
        data.from = settings.lift_from;
        data.span = std::max(settings.lift_to - settings.lift_from, 1e-3f);
        std::copy(settings.lift.begin(), settings.lift.end(), data.lift[0]);
        std::copy(people.begin(), people.end(), data.lift[1]);
        shared.dev->flush_buffer(b);
    };
    double went = dt_;
    if (by_spot_) {
        place_of(c.scene->effects->exposure, c.slot);
        spot = shared.lighting;
        const Exposure* first = now_.measured != Measured::Spot ? began(*c.scene->effects, went) : nullptr;
        if (first && first->spot && std::max(first->lift.size(), first->people.lift.size()) <= kLift) {
            place_of(*first, c.slot + kSlots);
            meter(c, *first, scene, 0, spot, false, true);
        } else {
            went = dt_;
        }
    }
    // Stop the eye only. Compensation, limits and light units remain live.
    meter(c, c.scene->effects->exposure, scene, hold ? 0.0 : went, spot, hold);
    if (by_spot_) {
        memory_barrier(c.cb, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        const VkBufferCopy all = {0, 0, kExposureBytes};
        vkCmdCopyBuffer(c.cb, exposure_.buffer, read_[c.slot].buffer, 1, &all);
        memory_barrier(c.cb, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);
        reads_[c.slot] = true;
        asked_in_[c.slot] = c.number;
        std::copy_n(c.scene->effects->exposure.position, 3, asked_[c.slot]);
        asked_[c.slot][3] = c.scene->effects->exposure.visibility_floor;
        asked_[c.slot][4] = c.scene->effects->exposure.alternate_probe;
    }
    metered_ = true;
    c.exposure_buffer = exposure_.buffer;
    shown_into(c, c.fog_buffer, offsetof(FogNumbers, shown));
}

VkImageView Final::record(Context& c, const Shared& shared, VkImageView scene, VkImageView game, const Output& out, VkImageView depth, bool enlarged, VkExtent2D size, VkExtent2D area) {
    if (!size.width) size = c.extent, area = c.area.extent;
    const uint32_t encoding = static_cast<uint32_t>(out.encoding);
    if (!pipes_[encoding]) return VK_NULL_HANDLE;
    if (!sizes(c, shared, picture_, no_picture_, kFormats[encoding], "own picture")) return VK_NULL_HANDLE;
    if (!prepared_) prepare(c, shared);
    open_ = false;
    const float known = known_;
    const Effects* e = c.scene ? c.scene->effects.get() : nullptr;
    const bool shown = c.area.extent.width && c.area.extent.height;
    const bool measure = !(known > 0) && shown;
    // The picture to sharpen has the finer steps of the PQ one: differences between its points are enlarged. For sRGB it holds square roots.
    const uint32_t drawn_as = out.encoding == Output::Encoding::Srgb ? static_cast<uint32_t>(kShowPq) : encoding;
    const float sharpness = e && shown && enlarged ? e->sharpness : 0.0f;
    const bool sharpen = sharpness > 0.0f && pipes_[drawn_as] && sharpen_[encoding] && sizes(c, shared, unsharp_, no_unsharp_, kFormats[drawn_as], "own picture, not sharpened");
    if (measure) this->measure(c, shared, scene);
    prepared_ = false;
    if (e && shown && (c.number == 1 || c.number % 300 == 0)) {
        const auto& settings = e->exposure;
        const char* source = by_spot_ ? "light at target" : measure ? (settings.by_light ? "picture (light unavailable)" : "picture")
                                                            : now_.measured == Measured::Light ? "open ground (spot unavailable)" : "fixed";
        NXLOG_I("own", "exposure mode %u, %s, target %.2f %.2f %.2f, %s visibility %.3f", settings.mode, source,
                settings.position[0], settings.position[1], settings.position[2], settings.alternate_probe ? "fixed" : "minimum", settings.visibility_floor);
    }
    const bool glow = e && e->bloom.strength > 0.0f && shown && std::min(c.area.extent.width, c.area.extent.height) >= kSmallest && bloom_sizes(c, shared);
    if (glow) bloom(c, *e, scene, size, area, measure ? 0.0f : known);

    colorless_ += e && (e->fog.of_place || e->height_fog.of_place) && !c.fog_place;
    if (colorless_ && c.number % 300 == 0) {
        NXLOG_I("own", "fog in the colours of its place: left out in %u frames, the place's light is not there", colorless_);
        colorless_ = 0;
    }
    Picture paint[2];
    if (e && e->painting.cracks && e->painting.canvas && c.texture) {
        paint[0] = c.texture(e->painting.cracks);
        paint[1] = c.texture(e->painting.canvas);
        if (!(paint[0].view && paint[1].view) && c.number % 300 == 0) NXLOG_I("own", "the painting's textures are not there: left out");
    }
    const bool late_contrast = e && c.contrast.grid && !c.contrast.in_scene;   // there was no memory for fogged_: without it a bright place would be far too bright
    FinalUniforms u = {};
    u.range[1] = u.range[2] = 1.0f;
    kept_of(u.kept, e ? e->tone.cut_before : 0);
    kept_of(u.kept_after, e ? e->tone.cut_after : 0);
    u.light[0] = out.encoding == Output::Encoding::Linear ? out.gain : out.paper_nits;   // for a picture without a curve
    u.mode[1] = encoding;
    if (e) {
        const ToneCurve& t = e->tone;
        const float white = std::max(t.white, 0.01f);
        u.curve[0] = t.contrast;
        u.curve[1] = t.start;
        u.curve[2] = t.length;
        u.curve[3] = t.toe;
        u.range[0] = brightest(out, e);
        u.range[1] = 1.0f / white;
        if (out.encoding == Output::Encoding::Linear) {
            u.range[1] = out.gain / white;
        } else if (out.encoding == Output::Encoding::Pq) {
            u.range[1] = 1.0f;
            u.light[0] = t.nits;
        }
        u.range[2] = measure ? 1.0f : known;
        u.range[3] = glow ? e->bloom.strength : 0.0f;
        u.light[3] = t.wide;
        u.mode[0] = t.contrast > 0.0f && t.start > 0.0f && t.start < white;
        u.mode[2] = measure;
        if (e->grade.on) grade(e->grade, t, u);
        old_looks(*e, u);
        if (paint[0].view && paint[1].view) {
            painting(e->painting, t, c, u);
            u.mode[3] |= 4;
        }
        wash(*e, c, u);
        if (depth && wants_depth(*c.scene)) fog(*e, c, air_, depth, u);
        if (late_contrast) press(c, u);
        if (glow) {
            float uv[2];
            limit_of(uv, bloom_area(c.extent, c.area.extent, 0, e->glow_as_drawn), bloom_extent(c.extent, 0, e->glow_as_drawn));
            u.light[1] = uv[0];
            u.light[2] = uv[1];
        }
    } else if (out.encoding == Output::Encoding::Srgb) {
        u.mode[1] = 3;
    }
    if (out.encoding == Output::Encoding::Linear && out.wide) u.mode[1] = 4;
    if (out.encoding == Output::Encoding::Srgb && sharpen) u.mode[1] = 5;
    std::memcpy(uniforms_[c.slot].mapped, &u, sizeof u);
    shared.dev->flush_buffer(uniforms_[c.slot]);
    if (metered_ && (u.air.kind[2] & kFogAsShown)) shown_into(c, uniforms_[c.slot].buffer, offsetof(FinalUniforms, air) + offsetof(FogNumbers, shown));   // an earlier step has often laid the fog
    const VkDescriptorSet set = show_sets_[c.slot];
    write_set(d_, set, sampler_, {scene, game ? game : scene, glow ? bloom_[0][0].view : scene}, 4, exposure_.buffer);
    const VkDescriptorBufferInfo bi = {uniforms_[c.slot].buffer, 0, sizeof u};
    const VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 3, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &bi, nullptr};
    const bool in_air = u.air.away[3] != 0 || u.air.kind[0] || u.rim[0] > 0 || u.haze[3] != 0;
    plain_ = !in_air && !u.mode[3] && !(u.negative[2] > 0) && u.contrast[3] == 0;
    const VkDescriptorImageInfo di = {sampler_, in_air ? depth : scene, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    const VkWriteDescriptorSet more[2] = {
        w, {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 5, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &di, nullptr, nullptr}};
    vkUpdateDescriptorSets(d_, 2, more, 0, nullptr);
    write_light(d_, set, sampler_, c, scene, c.fog_place ? c.fog_place : no_cube_.view);
    write_image(d_, set, 9, sampler_, late_contrast ? c.contrast.grid : no_block_.view);     // mostly the early step's, as 14
    write_image(d_, set, 14, sampler_, late_contrast && c.surface_image ? c.surface_image : scene);
    for (uint32_t i = 0; i < 2; ++i) write_image(d_, set, 10 + i, sampler_, u.mode[3] & 4 ? paint[i].view : scene);
    write_image(d_, set, 12, sampler_, u.air.kind[3] ? c.ground_depth : scene);

    const gfx::Image& drawn = sharpen ? unsharp_ : picture_;
    pass_begin(c.cb, drawn, c.extent);      // the two halves cover it
    vkCmdBindDescriptorSets(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, show_pipe_layout_, 0, 1, &set, 0, nullptr);
    const VkRect2D rest = {{static_cast<int32_t>(c.area.extent.width), 0}, {c.extent.width - c.area.extent.width, c.extent.height}};
    for (uint32_t show_game = 0; show_game < 2; ++show_game) {
        const VkRect2D& r = show_game ? rest : c.area;
        if (!r.extent.width) continue;
        vkCmdBindPipeline(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipes_[(plain_ && !show_game ? kPlainSrgb : kShowSrgb) + (sharpen ? drawn_as : encoding)]);
        vkCmdPushConstants(c.cb, show_pipe_layout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof show_game, &show_game);
        vkCmdSetScissor(c.cb, 0, 1, &r);
        vkCmdDraw(c.cb, 3, 1, 0, 0);
    }
    pass_end(c.cb, drawn);
    if (!sharpen) {
        if (unsharp_ && !(sharpness > 0.0f)) {
            shared.retired->push(unsharp_, c.number);
            unsharp_ = {};
        }
        return picture_.view;
    }
    const VkDescriptorSet sharpen_set = sharpen_sets_[c.slot];
    const VkDescriptorImageInfo from = {sampler_, unsharp_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    const VkWriteDescriptorSet sw = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sharpen_set, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &from, nullptr, nullptr};
    vkUpdateDescriptorSets(d_, 1, &sw, 0, nullptr);
    pass_begin(c.cb, picture_, c.extent);
    vkCmdBindPipeline(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, sharpen_[encoding]);
    vkCmdBindDescriptorSets(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, sharpen_pipe_layout_, 0, 1, &sharpen_set, 0, nullptr);
    SharpenPush push = {{static_cast<int32_t>(c.area.extent.width) - 1, static_cast<int32_t>(c.area.extent.height) - 1}, sharpness, encoding};
    for (const VkRect2D& r : {c.area, rest}) {   // the game's own half is only copied
        if (!r.extent.width) continue;
        vkCmdPushConstants(c.cb, sharpen_pipe_layout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof push, &push);
        vkCmdSetScissor(c.cb, 0, 1, &r);
        vkCmdDraw(c.cb, 3, 1, 0, 0);
        push.strength = 0.0f;
    }
    pass_end(c.cb, picture_);
    return picture_.view;
}

}  // namespace nxrt::own
