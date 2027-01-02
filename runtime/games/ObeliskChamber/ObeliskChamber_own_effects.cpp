// SPDX-License-Identifier: GPL-3.0-or-later
// [gfx] own_renderer, the game's side: reads the sky, the fog and the final picture's settings (nxrt/own_effects.h): exposure, bloom, colour
// grading and the tone curve. The place is the start of a render graph's execution (update 131072): the frame's settings are complete then.
// Nothing is changed in the game.
//
// The game's sky and fog colours are small ramp textures, by the height of the direction. Each time of day has some, and the environment
// mixes those of two times, with a brightness for each. The game draws them into cube maps on the GPU; here their texels are read from the
// resource in memory, so no image of the game is needed. The light around the sun is a cube map of the resource, and is read the same way.
//
// Values are read one group at a time. A group that cannot be read, or holds a value that makes no sense, keeps its defaults and is counted.
// All reading is done inside guarded(): what owns memory is made before it, and what logs or locks comes after it.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <memory>
#include <mutex>

#include "ObeliskChamber_own_pushes.h"
#include "ObeliskChamber_own_reader.h"
#include "ObeliskChamber_own_texels.h"
#include "nxrt/hooks.h"
#include "nxrt/log.h"
#include "nxrt/own_color.h"

namespace nxrt::games::ObeliskChamber::own_read {
namespace {
constexpr const char* kTag = "own";
constexpr uint32_t kMaxNodes = 4096;
constexpr Addr kGraphicsMode = 0x33b8;                 // in the graphics object: 2, 4 and 6 make an HDR10 picture, 3 to 6 work in BT.2020,
                                                       // 5 and 6 take textures' and lights' colours for Display P3
// What a graph of the 3D scene holds. The passes of all these have the same argument, and the same owner in their closure.
struct NodeKind { Addr table; uint32_t closure; };     // the node's type, and where its closure lies in it
enum : uint32_t { kBuildLut, kSky, kFog, kHeightFog, kSkyRim = 7 };
// A setting of the game: a value of its own, a byte that says whether it counts, and the value of the settings it is based on.
float setting(Reader& r, Addr params, uint32_t flag, float lowest, float highest) {
    const float v = r.get<float>(params, r.get<uint8_t>(params, flag) ? flag - 4 : flag + 32);
    r.ok = r.ok && v >= lowest && v <= highest;        // false for NaN too
    return v;
}
std::array<float, 3> colour(Reader& r, Addr params, uint32_t flag) {
    const auto v = r.get<std::array<float, 4>>(params, r.get<uint8_t>(params, flag) ? flag - 16 : flag + 48);
    for (int i = 0; i < 3; ++i) r.ok = r.ok && v[i] >= 0.0f && v[i] <= 1e5f;
    return {v[0], v[1], v[2]};
}
float number(Reader& r, Addr base, uint64_t offset, float lowest, float highest) {
    const float v = r.get<float>(base, offset);
    r.ok = r.ok && v >= lowest && v <= highest;
    return v;
}

struct Frame {
    Addr settings = 0, view = 0, graphics = 0;
    Addr camera = 0;
    Addr owner = 0;                                    // of the passes
    Addr environment = 0;                              // sun, moon and the sky's textures. 0: none
    Addr sky = 0;                                      // the sky pass's object, 0: no sky is drawn
    Addr height_fog = 0;                               // that pass's settings
    uint32_t passes = 0;                               // a bit for each of kKinds
    bool has(uint32_t kind) const { return passes >> kind & 1; }
};

// The graph's frame, when it draws the 3D scene.
bool find_frame(Addr graph, Addr argument, Frame& f) {
    Reader r;
    const Addr begin = r.ptr(graph, 48), end = r.ptr(graph, 56);
    if (!r.ok || end <= begin || (end - begin) / 8 > kMaxNodes || !r.span(begin, end - begin)) return false;
    const NodeKind kKinds[] = {{kMain + own_addresses().kLutNode, 144}, {kMain + own_addresses().kSkyNode, 160}, {kMain + own_addresses().kFogNode, 192}, {kMain + own_addresses().kHeightFogNode, 336},
                                   {kMain + own_addresses().kBloomGenerateNode, 224}, {kMain + own_addresses().kBloomCompositeNode, 160}, {kMain + own_addresses().kExposureNode, 224}, {kMain + own_addresses().kSkyBlurNode, 272}};
    const uint32_t kKindCount = std::size(kKinds);
    Addr closure = 0, sky = 0;
    for (Addr at = begin; at + 8 <= end; at += 8) {
        Reader n;
        const Addr node = n.ptr(at, 0), table = n.ptr(node, 0);
        if (!n.ok) continue;
        for (uint32_t k = 0; k < kKindCount; ++k) {
            if (table != kKinds[k].table) continue;
            if (!(n.get<uint8_t>(node, 84) & 1) || !n.ok) break;   // switched off: the graph skips it
            closure = node + kKinds[k].closure;
            if (k == kSky) sky = closure;

            if (k == kHeightFog) f.height_fog = node + 96;
            f.passes |= 1u << k;
        }
    }
    if (!closure) return false;
    f.settings = r.ptr(r.ptr(argument, 0), 8);
    f.view = r.ptr(argument, 8);
    f.owner = r.ptr(closure, 8);
    f.graphics = r.ptr(f.owner, 0);
    Reader e, s, l;                                    // every pass's owner knows it, whether a sky is drawn or not
    f.environment = e.ptr(e.ptr(e.ptr(closure, 8), 8), 288);
    if (!e.ok) f.environment = 0;
    if (sky) f.sky = s.ptr(sky, 8);
    f.camera = l.ptr(l.ptr(closure, 8), 24);
    if (!l.ok) f.camera = 0;
    return r.ok;
}

bool read_tone(const Frame& f, own::ToneCurve& out) {
    Reader r;
    own::ToneCurve t;
    const auto shape = r.get<std::array<float, 4>>(kMain, own_addresses().kCurve);
    const float base = number(r, kMain, own_addresses().kDisplayBase, 1, 10000), standard = number(r, kMain, own_addresses().kDisplayStandard, 1, 10000), peak = number(r, kMain, own_addresses().kDisplayPeak, 1, 10000);
    const auto mode = r.get<uint32_t>(f.graphics, kGraphicsMode);
    if (!r.ok || mode > 16 || !(shape[0] > 0.01f && shape[0] < 10) || !(shape[1] > 0.001f && shape[1] < 1) || !(shape[2] >= 0 && shape[2] < 1) ||
        !(shape[3] > 0.1f && shape[3] < 10)) return false;
    t.contrast = shape[0];
    t.start = shape[1];
    t.length = shape[2];
    t.toe = shape[3];
    t.white = standard / base;
    t.peak = peak / base;
    t.nits = base;
    t.wide = mode >= 3 && mode <= 6;
    t.p3 = mode == 5 || mode == 6;
    t.native_hdr = mode == 2 || mode == 4 || mode == 6;
    t.cut_before = 2;                     // by the exposure and by the upscaler, which always run
    t.cut_after = 1;
    out = t;
    return true;
}

// The depth of field. While exploring it is the place's own: the far background gets soft. Close fights move the focus to one of the fighters, the
// cutscenes set a lens for each shot, and battles from above and the world map turn it off; all of them write the same settings.
bool read_lens(const Frame& f, own::Lens& out) {
    Reader r;
    const Addr p = r.ptr(f.settings, 128);
    if (!r.get<int32_t>(p, r.get<uint8_t>(p, 96) ? 92 : 128)) return r.ok;
    own::Lens l;
    const float stop = setting(r, p, 176, 0.01f, 1e4f);
    l.distance = setting(r, p, 256, 0.0f, 1e6f);
    l.front = r.get<uint8_t>(p, r.get<uint8_t>(p, 330) ? 329 : 360) & 1;
    if (r.ptr(r.ptr(f.camera, 0), 120) != kMain + own_addresses().kFocalLength) return false;   // the camera with a focal length: other kinds have none
    const float focal = number(r, f.camera, 100, 0.0f, 1e5f);            // mm
    l.size = focal * (focal / stop) / std::max(l.distance * 1000 - focal, 1e-4f);
    if (!r.ok || !(l.size >= 0 && l.size <= 1e9f)) return false;
    out = l;
    return true;
}

// The game sharpens what its upscaler made, in every place alike: no settings file changes it.
bool read_sharpness(const Frame& f, float& out) {
    Reader r;
    const Addr p = r.ptr(f.settings, 160);
    const bool upscales = r.get<int32_t>(p, r.get<uint8_t>(p, 96) ? 92 : 128) != 0;
    if (!r.ok || !upscales) return r.ok;
    const float s = setting(r, p, 336, 0.0f, 10.0f);
    if (r.ok) out = s;
    return r.ok;
}

// The motion blur. The option for it in the settings menu changes this same setting ([fefw] motion_blur).
bool read_shutter(const Frame& f, own::Shutter& out) {
    Reader r;
    const Addr p = r.ptr(f.settings, 320);
    own::Shutter s;
    const auto points = r.get<int32_t>(p, r.get<uint8_t>(p, 96) ? 92 : 128);
    if (!r.ok || points < 0 || points > 1024) return false;
    if (points < 2) return true;
    const float strength = setting(r, p, 176, 0.0f, 100.0f);
    if (!(strength > 0)) return r.ok;
    s.open = strength / setting(r, p, 256, 1.0f, 1e6f);
    // What the game's clock went on by with its last frame, in ticks of 32 ns.
    const auto ticks = r.get<int64_t>(r.ptr(kMain + own_addresses().kClock, 3360), 8);
    if (!r.ok) return false;
    s.points = static_cast<uint32_t>(points);
    if (ticks > 0) s.frame = std::min(static_cast<float>(ticks) / 31.25e6f, 1.0f);
    out = s;
    return true;
}

// Blows, the zoom between the map and a fight, gambits and cutscenes set it for a moment. No place has it by itself.
bool read_streaks(const Frame& f, own::Streaks& out) {
    Reader r;
    const Addr p = r.ptr(f.settings, 168);
    own::Streaks s;
    s.strength = setting(r, p, 96, -1e3f, 1e3f);
    if (!r.ok || !(s.strength > 0)) return r.ok;
    const auto points = r.get<int32_t>(p, r.get<uint8_t>(p, 176) ? 172 : 208);
    for (int i = 0; i < 2; ++i) s.center[i] = setting(r, p, 256 + 80 * i, -10.0f, 10.0f);
    if (!r.ok || points < 0 || points > 1024) return false;
    s.points = static_cast<uint32_t>(points);          // below 2 there are none
    out = s;
    return true;
}

// Menus and a few events make the whole picture soft. The game eases the radius itself.
bool read_soften(const Frame& f, own::Soften& out) {
    Reader r;
    const Addr p = r.ptr(f.settings, 304);
    own::Soften s;
    s.radius = setting(r, p, 176, -1e3f, 1e3f);
    if (!r.ok || !(s.radius > 0)) return r.ok;
    const auto repeats = r.get<int32_t>(p, r.get<uint8_t>(p, 96) ? 92 : 128);
    if (!r.ok || repeats < 0 || repeats > 64) return false;
    s.repeats = static_cast<uint32_t>(std::max(repeats, 1));   // the game goes over it once in any case
    out = s;
    return true;
}

// Turning back time in a battle and at the hub's perch switches it on and moves the progress. No settings file has it.
bool read_time_back(const Frame& f, own::TimeBack& out) {
    Reader r;
    const Addr p = r.ptr(f.settings, 288);
    const bool on = r.get<uint8_t>(p, r.get<uint8_t>(p, 90) ? 89 : 120) & 1;
    if (!r.ok || !on) return r.ok;
    own::TimeBack t;
    t.wash = std::clamp(setting(r, p, 168, -1e3f, 1e3f), 0.0f, 1.0f);
    t.dark = colour(r, p, 272);
    t.bright = colour(r, p, 400);
    t.tint = colour(r, p, 528);
    t.tint_share = std::clamp(setting(r, p, 632, -1e3f, 1e3f), 0.0f, 1.0f);
    t.progress = std::clamp(setting(r, p, 712, -1e3f, 1e3f), 0.0f, 1.0f);
    for (int i = 0; i < 3; ++i) t.parts[i] = setting(r, p, 952 + 80 * i, 0.0f, 1e6f);
    if (!r.ok || !(t.parts[0] + t.parts[1] + t.parts[2] > 0)) return false;
    out = t;
    return true;
}

bool read_bloom(const Frame& f, float white, own::Bloom& out) {
    Reader r;
    const Addr p = r.ptr(f.settings, 176);
    const float intensity = setting(r, p, 96, -1e3f, 1e3f), threshold = setting(r, p, 176, 0, 1e6f), knee = setting(r, p, 256, 0, 10),
                stops = setting(r, p, 336, -30, 30);
    // The threshold is in units of the display's white, which is another number in some modes.
    const auto mode = r.get<uint32_t>(f.graphics, kGraphicsMode);
    const Addr unit = mode >= 2 && mode <= 6 ? r.ptr(kMain + own_addresses().kDisplayUnits, 8 * (mode - 2)) : kMain + own_addresses().kDisplayStandard;
    const float units = number(r, unit, 0, 1, 10000) / number(r, kMain, own_addresses().kDisplayBase, 1, 10000);
    if (!r.ok || !(white > 0)) return false;
    out.strength = std::clamp(intensity, 0.0f, 100.0f) * std::exp2(stops - 3.0f);
    out.threshold = threshold * units / white;
    out.knee = knee;
    return true;
}

bool read_grade(const Frame& f, own::Grade& out) {
    Reader r;
    own::Grade g;
    const Addr p = r.ptr(f.settings, 200);
    g.temperature = setting(r, p, 168, 1000, 40000);
    g.tint = setting(r, p, 248, -10, 10);
    const float gain = std::exp2(setting(r, p, 456, -20, 20));
    const auto filter = colour(r, p, 352);
    for (int i = 0; i < 3; ++i) g.gain[i] = filter[i] * gain;
    g.hue = setting(r, p, 536, -360, 360);
    g.saturation = 1 + setting(r, p, 616, -100, 1000) / 100;
    // Each band is a colour whose difference from grey counts, and an offset.
    const auto band = [&](uint32_t colour_flag, uint32_t offset_flag, float (&to)[3]) {
        auto c = colour(r, p, colour_flag);
        for (float& v : c) v = v <= 0.04045f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f);
        const float grey = 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2], offset = 1 + setting(r, p, offset_flag, -1, 100);
        for (int i = 0; i < 3; ++i) to[i] = offset + std::max(c[i] - grey, 0.0f);
    };
    band(720, 824, g.shadows);
    band(1088, 1192, g.midtones);
    band(1296, 1400, g.highlights);
    constexpr uint32_t kRange[4] = {904, 984, 1480, 1560};
    for (int i = 0; i < 4; ++i) g.range[i] = setting(r, p, kRange[i], -1e3f, 1e3f);
    if (!r.ok) return false;
    g.on = true;
    out = g;
    return true;
}

// Personal talks set the one over the whole picture (136), by a command in their text. One event has the one over people alone (144).
bool read_soft_glow(const Frame& f, uint32_t at, own::SoftGlow& out) {
    Reader r;
    own::SoftGlow g;
    const Addr p = r.ptr(f.settings, at);
    g.amount = std::max(setting(r, p, 176, -1e3f, 1e3f), 0.0f);
    g.contrast = setting(r, p, 96, 0, 100);
    if (!r.ok) return false;
    out = g;
    return true;
}

bool read_haze(const Frame& f, own::Haze& out) {
    Reader r;
    own::Haze h;
    const Addr p = r.ptr(f.settings, 328);
    if (r.get<uint8_t>(p, r.get<uint8_t>(p, 90) ? 89 : 120) & 1) {
        h.speed = setting(r, p, 168, -100, 100);
        h.start = setting(r, p, 248, 0, 1e6f);
        h.range = setting(r, p, 328, 0, 1e6f);
        h.amount = setting(r, p, 408, -200, 200) * 0.005f;
        h.across = setting(r, p, 488, 0, 1e4f);
        h.down = setting(r, p, 568, 0, 1e4f);
    }
    if (!r.ok) return false;
    out = h;
    return true;
}

// The two looks of memories and shocks. Their settings are always there, and off nearly always.
bool read_old_looks(const Frame& f, own::OldPhoto& photo, own::Negative& negative) {
    Reader r;
    own::OldPhoto o;
    own::Negative n;
    const Addr p = r.ptr(f.settings, 280), q = r.ptr(f.settings, 256);
    const auto on = [&](Addr at) { return (r.get<uint8_t>(at, r.get<uint8_t>(at, 90) ? 89 : 120) & 1) != 0; };
    if (on(p)) {
        o.on = true;
        o.blue = setting(r, p, 168, -10, 10);
        o.red = setting(r, p, 248, -10, 10);
        o.amount = setting(r, p, 328, -10, 10);
        const auto tint = colour(r, p, 432);
        std::copy(tint.begin(), tint.end(), o.tint);
        o.tint_amount = setting(r, p, 536, -10, 10);
    }
    if (on(q)) {
        n.power = setting(r, q, 168, 0, 100);
        n.amount = setting(r, q, 248, 0, 1);
    }
    if (!r.ok) return false;
    photo = o;
    negative = n;
    return true;
}

// ---- The sky and the fog ----
// brighter, darker: parts of the way to the new brightness that this frame goes, 1 - exp(-speed * time).
// Test the target against the exposure zones. The first inclusive zone wins.
bool meter_zone(Addr environment, const float* position, float& indoors) {
    Reader r;
    if (r.get<uint8_t>(environment, 832) & 1) {
        const Addr begin = r.ptr(environment, 808), end = r.ptr(environment, 816);
        if (!r.ok || end < begin || (end - begin) % 92 || (end - begin) / 92 > 4096) return false;
        for (Addr at = begin; at < end; at += 92) {
            const auto box = r.get<std::array<float, 7>>(at, 64);
            if (!r.ok) return false;
            bool inside = true;
            for (unsigned i = 0; i < 3; ++i) {
                const float half = box[i + 3] * 0.5f;
                inside &= box[i] - half <= position[i] && position[i] <= box[i] + half;
            }
            if (!inside) continue;
            if (!(box[6] >= 0 && box[6] <= 1)) return false;
            indoors = box[6];
            return true;
        }
    }
    const float outside = number(r, environment, 836, 0, 1);
    if (r.ok) indoors = outside;
    return r.ok;
}

bool read_exposure(const Frame& f, own::Exposure& out, float& brighter, float& darker) {
    Reader r;
    own::Exposure e;
    const auto mode = r.get<uint32_t>(f.view, 0);
    e.slope = number(r, f.view, 8, 0, 4);
    e.bias = number(r, f.view, 20, -30, 30);
    e.min_ev = number(r, f.view, 32, -40, 40);
    e.max_ev = number(r, f.view, 44, -40, 40);
    e.offset = number(r, f.view, 56, -20, 20);
    const float up = number(r, f.view, 80, 0, 1), down = number(r, f.view, 84, 0, 1);
    if (!r.ok || e.max_ev < e.min_ev) return false;
    e.mode = mode;
    if (mode == 1) {                                   // the EV is set, and nothing is measured
        e.slope = 0;
        e.min_ev = -40;
        e.max_ev = 40;
    }
    // It goes by the light at a spot near the player, or by the picture. A curve makes bright places brighter than 0.18 and dark ones darker.
    e.by_light = r.get<uint8_t>(f.view, 112) & 1;
    if (r.get<uint32_t>(f.view, 120) == 1) e.bright_contrast = number(r, f.view, 124, 0, 10);
    if (!e.by_light) e.target = 0.18f;
    if (e.by_light && e.slope != 0 && mode <= 5) {
        Reader spot;
        const auto position = spot.get<std::array<float, 3>>(f.view, 68);
        const float floor = number(spot, f.view, 116, 0, 1);
        const bool fixed = spot.get<uint8_t>(f.view, 113) != 0;
        if (spot.ok && std::all_of(position.begin(), position.end(), [](float v) { return std::abs(v) < 1e7f; })) {
            std::copy_n(position.begin(), 3, e.position);
            e.visibility_floor = floor;
            e.missing_zone = !meter_zone(f.environment, e.position, e.indoors);
            // The fixed target selects both a probe list and the shader that uses +116 verbatim.
            e.alternate_probe = fixed;
            e.spot = true;
        }
    }
    const auto curve = [&](uint32_t on, uint32_t numbers, uint32_t ramp, std::vector<float>& lift) {
        if (!e.by_light || r.get<uint8_t>(f.view, on) != 1) return;
        const float least = number(r, f.view, numbers, -20, 20), range = number(r, f.view, numbers + 4, -20, 20);
        const Texels t = texels(r, r.ptr(f.view, ramp), kR8, 1);
        if (!r.ok) return;
        lift.resize(t.width);
        for (uint32_t x = 0; x < t.width; ++x) lift[x] = *reinterpret_cast<const uint8_t*>(t.texel(x, 0, 1)) / 255.0f * range + least;
    };
    curve(89, 92, 128, out.lift);
    if (!r.ok) return false;
    // People go by a second set of the same numbers. When it cannot be read they are shown as the place is.
    own::Exposure::People& p = e.people;
    p.slope = mode == 1 ? 0 : number(r, f.view, 12, 0, 4);
    p.bias = number(r, f.view, 24, -30, 30);
    p.min_ev = mode == 1 ? -40 : number(r, f.view, 36, -40, 40);
    p.max_ev = mode == 1 ? 40 : number(r, f.view, 48, -40, 40);
    p.offset = number(r, f.view, 60, -20, 20);
    curve(100, 104, 144, out.people.lift);
    p.on = r.ok && p.max_ev >= p.min_ev && (p.slope == 0) == (e.slope == 0);
    brighter = up;
    darker = down;
    e.lift.swap(out.lift);                             // e owns no memory while something is read
    if (p.on) e.people.lift.swap(out.people.lift);
    out = std::move(e);
    return true;
}

Texels read_ramp(Reader& r, Addr texture, own::Ramp& out) {   // one texel wide, from the top to the bottom of the sky
    const Texels t = texels(r, texture, kRgba8Srgb, 4);
    if (!r.ok) return t;
    static const auto linear = [] {
        std::array<float, 256> v;
        for (int i = 0; i < 256; ++i) v[i] = i <= 10 ? i / 255.0f / 12.92f : std::pow((i / 255.0f + 0.055f) / 1.055f, 2.4f);
        return v;
    }();
    out.resize(t.height);
    for (uint32_t y = 0; y < t.height; ++y) {
        const auto* p = reinterpret_cast<const uint8_t*>(t.texel(0, y, 4));
        out[y] = {linear[p[0]], linear[p[1]], linear[p[2]]};
    }
    return t;
}
float from_half(Reader& r, uint16_t h) {
    const int e = h >> 10 & 31, m = h & 1023;
    r.ok = r.ok && e != 31;                            // infinite or not a number
    const float v = e ? std::ldexp(static_cast<float>(m + 1024), e - 25) : std::ldexp(static_cast<float>(m), -24);
    return h >> 15 ? -v : v;
}
// As the game changes a saturation: in HSV, in the space its picture is made in, which is the scene's too. Takes a stored colour.
using Color = std::array<float, 3>;
Color saturate(Color c, float by, const own::ToneCurve& tone) {
    c = own::turned(own::to_working(tone), c);
    const float top = std::max({c[0], c[1], c[2]}), low = std::min({c[0], c[1], c[2]});
    if (top > low) by = std::min(by, top / (top - low));
    for (float& v : c) v = top - (top - v) * by;
    return c;
}
// The environment has two sets of colours: one that lights the world, and one that is seen as the sky and the fog. The second one's fields:
constexpr uint32_t kSeenRamp = 192, kSeenFogRamp = 288, kSeenGlow = 240, kFirstSet = 184;   // the first set lies kFirstSet bytes before it
struct Mix {                                           // what the second set makes of its two times of day
    float part[2] = {1, 0};                            // of each
    float level[2] = {0, 0};                           // brightness of a ramp's white
    float glow[2] = {0, 0};                            // factors for the light around the sun
    float saturation = 1;
};
Mix read_mix(Reader& r, Addr env) {
    Mix m;
    m.part[1] = number(r, env, 344, 0, 1);
    m.part[0] = 1 - m.part[1];
    for (int i = 0; i < 2; ++i) {
        m.level[i] = number(r, env, 348 + 4 * i, 0, 1e6f);
        m.glow[i] = number(r, env, 356 + 4 * i, 0, 1e6f);
    }
    m.saturation = 1 - number(r, env, 364, -10, 1);
    // How many of the two are ramps; a ramp comes first. The other is a cube map, or there is none: the underworld has one look for the whole day,
    // and then nothing of a second one is seen. No file of the game's has cube maps.
    const auto ramps = r.get<uint32_t>(env, 336);
    r.ok = r.ok && (ramps == 2 || (ramps == 1 && m.part[1] == 0));
    return m;
}
// The colours at `field` for this moment. `spare` is memory for the second ramp.
Texels read_mixed_ramp(Reader& r, Addr env, uint32_t field, const Mix& m, own::Ramp& out, own::Ramp& spare) {
    Texels t;
    for (int i = 0; i < 2 && r.ok; ++i) {
        if (!(m.part[i] > 0)) continue;
        uint32_t at = field + 24 * i;
        const auto has = [&] { return r.get<uint8_t>(env, at + 16) == 1; };
        if (field == kSeenFogRamp && !has()) at = kSeenRamp + 24 * i;   // skies of rain and sandstorms: the fog has the sky's own colours
        if (!has()) at -= kFirstSet;                   // the set has none of its own
        spare.clear();
        t = read_ramp(r, r.ptr(env, at), spare);
        if (!r.ok) break;
        if (out.empty()) out.assign(256, {});
        for (size_t row = 0; row < out.size(); ++row) {
            const Color c = own::at(spare, (static_cast<float>(row) + 0.5f) / static_cast<float>(out.size()));
            for (int k = 0; k < 3; ++k) out[row][k] += c[k] * m.level[i] * m.part[i];
        }
    }
    return t;
}

// What the game multiplies the sky that is seen with, and the fog by height in its colours: a part of it that a place inside can take away, and
// its level. A place with a fixed exposure can say for which one its look was made. The sky keeps its brightness on the screen then.
float cave_stops(Reader& r, const Frame& f) {
    const Addr env = f.environment;
    if (r.get<uint8_t>(env, 188) != 1) return 0;
    const Addr base = r.ptr(f.settings, 80);
    if (r.get<uint32_t>(base, r.get<uint8_t>(base, 96) ? 92 : 128) != 1) return 0;
    return setting(r, r.ptr(f.settings, 88), 640, -40, 40) - number(r, env, 184, -40, 40);
}
float sky_level(Reader& r, const Frame& f) {
    const float stops = setting(r, r.ptr(f.settings, 8), 840, -24, 24) + cave_stops(r, f);
    return setting(r, r.ptr(f.settings, 0), 256, 0, 1) * number(r, f.environment, 376, 0, 1e6f) / 100 * std::exp2(std::clamp(stops, -40.0f, 40.0f));
}
// The level of the sky's colours in the fog over people's see-through cloth: the sky that lights the place, not the one that is drawn, and without
// the drawn one's own stops.
float veil_level(Reader& r, const Frame& f) {
    return setting(r, r.ptr(f.settings, 0), 176, 0, 1) * number(r, f.environment, 376, 0, 1e6f) / 100 * std::exp2(std::clamp(cave_stops(r, f), -40.0f, 40.0f));
}

// One of the environment's named lights. Names this short are stored as their length and their letters.
struct NamedLight { std::array<float, 3> direction{}, color{}, world{}; bool risen = true; };   // towards it, its colour in the sky and in the world, and whether it is not below the horizon
bool read_light(Addr environment, const char (&name)[5], NamedLight& out) {
    Reader r;
    const size_t length = name[3] ? 4 : 3;
    Addr node = r.ptr(environment, 592 + 16);
    for (int i = 0; r.ok && node && i < 16; ++i, node = r.ptr(node, 0)) {
        const auto letters = r.get<std::array<char, 5>>(node, 16);
        if (letters[0] != static_cast<char>(length << 1) || !std::equal(name, name + length, letters.begin() + 1)) continue;
        const auto direction = r.get<std::array<float, 3>>(node, 48), color = r.get<std::array<float, 3>>(node, 80), world = r.get<std::array<float, 3>>(node, 64);
        const float size = std::sqrt(direction[0] * direction[0] + direction[1] * direction[1] + direction[2] * direction[2]);
        for (const float v : color) r.ok = r.ok && v >= 0 && v < 1e9f;
        if (!r.ok || !(size > 0.5f && size < 2)) return false;
        for (int k = 0; k < 3; ++k) out.direction[k] = -direction[k] / size;
        out.color = color;
        out.world = world;
        // Its height is told by a second direction where there is one: the first can stay a little behind.
        Reader exact;
        const bool second = exact.get<uint8_t>(node, 112) != 0;
        const float height = second ? -exact.get<std::array<float, 3>>(node, 96)[1] : -direction[1];
        out.risen = exact.ok ? height >= 0 : direction[1] <= 0;
        return true;
    }
    return false;
}
constexpr char kSun[5] = "Sun", kMoon[5] = "Moon";
constexpr float kSunSize = 0.00935f;                   // half its angle in radians, and the unit of the moon's
constexpr float kLightInSky = 0.01f;                   // the sky takes this much of a light's colour
// Whether the game shows a light in its sky. It asks how long the colour is that the sky gets.
bool shows(const NamedLight& l) {
    float sum = 0;
    for (const float v : l.color) sum += v * kLightInSky * v * kLightInSky;
    return sum >= 0x1p-23f;
}

// A value high up in the sky and one low down, and the heights (y of the direction) between which the one becomes the other: four settings.
struct ByHeight {
    float above = 0, below = 0, high = 1, low = 0;
};
ByHeight by_height(Reader& r, Addr params, uint32_t flag, float lowest, float highest) {
    constexpr float kDegree = 3.14159265f / 180;
    ByHeight h;
    h.above = setting(r, params, flag, lowest, highest);
    h.below = setting(r, params, flag + 80, lowest, highest);
    h.high = std::sin((90 - setting(r, params, flag + 160, -180, 180)) * kDegree);
    h.low = std::sin(setting(r, params, flag + 240, -180, 180) * kDegree);
    return h;
}

uint64_t texture_handle(Reader& r, Addr texture, uint32_t id, uint32_t sampler) {
    const auto header = r.get<nvn::be::GuestHeader>(texture, 0);
    if (!r.ok || id > 0xfffff || sampler > 0xfff || header.magic != nvn::be::kGuestMagic || header.kind != static_cast<uint32_t>(nvn::be::Texture::kKind) || !header.host) return 0;
    return nvn::be::make_texture_handle(id, sampler) | uint64_t{own::texture_tag(reinterpret_cast<uint64_t>(header.host))} << 32;
}

// The two pictures of the painting look belong to its pass. Its settings are always there, and off in all places but one.
bool read_painting(const Frame& f, own::Painting& out, Addr (&maps)[2]) {   // maps: their texture objects
    Reader r;
    own::Painting g;
    const Addr p = r.ptr(f.settings, 336);
    if (r.get<uint8_t>(p, r.get<uint8_t>(p, 90) ? 89 : 120) & 1) {
        g.grains = setting(r, p, 168, 0, 1);
        g.grain_amount = setting(r, p, 248, 0, 1);
        g.grain_size = setting(r, p, 328, 0.001f, 10);
        g.relief = r.get<uint8_t>(p, r.get<uint8_t>(p, 402) ? 401 : 432) & 1 ? setting(r, p, 480, 0, 1) : 0.0f;
        g.light = setting(r, p, 560, 0, 1000);
        g.soft = setting(r, p, 640, 0, 1);
        g.turn = setting(r, p, 720, -3600, 3600);
        g.tilt = setting(r, p, 800, -3600, 3600);
        const auto ground = colour(r, p, 912);
        std::copy(ground.begin(), ground.end(), g.ground);
        g.crack_amount = setting(r, p, 1016, 0, 1);
        g.crack_start = setting(r, p, 1096, -10, 10);
        const Addr task = r.ptr(f.owner, 224);
        const auto sampler = r.get<uint32_t>(task, 256);
        const auto picture = [&](uint32_t at) { return texture_handle(r, r.ptr(task, at), r.get<uint32_t>(task, at + 8), sampler); };
        g.cracks = picture(264);
        g.canvas = picture(280);
        maps[0] = r.ptr(task, 264);
        maps[1] = r.ptr(task, 280);
        if (!g.cracks || !g.canvas) return false;
    }
    if (!r.ok) return false;
    out = g;
    return true;
}

// The clouds. The game works out their light from a picture of the sky when the time or the weather changes; an object of the environment's
// has what that needs. sun_shown: the sky shows its sun. map: the picture's texture object.
bool read_clouds(const Frame& f, const own::ToneCurve& tone, bool sun_shown, own::Clouds& out, Addr& map) {
    Reader r;
    own::Clouds c;
    const Addr env = f.environment, p = r.ptr(f.settings, 120);
    c.amount = setting(r, p, 96, 0, 1e3f);
    if (r.ok && c.amount == 0) return true;            // a clear sky
    c.density = setting(r, p, 256, 0, 1e4f);
    const ByHeight cover = by_height(r, p, 336, 0, 100);
    c.above = cover.above;
    c.below = cover.below;
    c.high = cover.high;
    c.low = cover.low;
    const auto tint = colour(r, p, 1104);
    const float gain = std::exp2(setting(r, p, 1208, -24, 24)) * kLightInSky;
    const auto flow = r.get<std::array<float, 3>>(p, r.get<uint8_t>(p, 896) ? 880 : 944);
    c.flow[0] = flow[0];
    c.flow[1] = flow[2];
    r.ok = r.ok && std::abs(flow[0]) <= 100 && std::abs(flow[2]) <= 100;
    c.speed = 0.01f * setting(r, p, 1000, -1e3f, 1e3f);
    if (r.get<uint8_t>(p, r.get<uint8_t>(p, 1282) ? 1281 : 1312) & 1) c.sky_behind = std::exp2(setting(r, p, 1360, -24, 24));
    // Their light has the colour of the sun that the sky shows, else the moon's, or one of its own. It comes from the sun until that is below the
    // horizon, then from the moon, whatever the sky shows.
    NamedLight sun, moon;
    const bool has_sun = read_light(env, kSun, sun), has_moon = read_light(env, kMoon, moon), from_sun = has_sun && sun.risen;
    const bool own_color = r.get<uint8_t>(env, 512) == 1;
    if (!has_moon && !(from_sun && (sun_shown || own_color))) return false;
    std::array<float, 3> color = sun_shown ? sun.color : moon.color;
    float own_gain = 1;
    if (own_color) {
        color = own::turned(own::to_working(tone), r.get<std::array<float, 3>>(env, 496));   // a stored colour, unlike the lights'
        own_gain = std::exp2(setting(r, p, 176, -24, 24));
    }
    const float around_moon = setting(r, p, 1440, 0, 1e3f);
    for (int i = 0; i < 3; ++i) {
        r.ok = r.ok && color[i] >= 0 && color[i] < 1e9f;
        c.light_color[i] = color[i] * tint[i] * gain * own_gain;
        c.moon_color[i] = sun_shown ? 0.0f : moon.color[i] * tint[i] * gain * around_moon;
    }
    // The game's own work on the clouds has these as well, but a cutscene's environment comes without it.
    const auto direction = from_sun ? sun.direction : moon.direction;
    const auto three = r.get<std::array<float, 3>>(p, r.get<uint8_t>(p, 688) ? 672 : 736);
    const std::array<float, 4> weights = {three[0], three[1], three[2], setting(r, p, 792, 0, 100)};
    float sum = 0;
    for (const float w : weights) {
        r.ok = r.ok && w >= 0 && w <= 100;
        sum += w;
    }
    if (!r.ok) return false;
    for (int i = 0; i < 3; ++i) c.light_direction[i] = direction[i];
    for (int i = 0; i < 4; ++i) c.weights[i] = weights[i] / std::max(sum, 1.0f);
    map = r.ptr(env, 528);
    const auto texture = r.get<uint32_t>(env, 536), sampler = r.get<uint32_t>(r.ptr(f.sky, 176), 128);
    if (!(c.map = texture_handle(r, map, texture, sampler))) return false;
    out = c;
    return true;
}

// The moon. The game draws it when there is no sun.
bool read_moon(const Frame& f, own::Moon& out, Addr& map) {
    Reader r;
    own::Moon m;
    NamedLight light;
    const Addr env = f.environment, p = r.ptr(f.settings, 8), holder = r.ptr(f.sky, 176);
    if (!read_light(env, kMoon, light)) return false;
    if (!shows(light)) return r.ok;
    const float gain = std::exp2(setting(r, p, 1000, -24, 24)) * kLightInSky;
    const auto shines = r.get<std::array<float, 3>>(env, 400);
    const auto halo = r.get<std::array<float, 3>>(env, 432);
    m.size = number(r, env, 416, 0, 100) * kSunSize;
    const float end = number(r, env, 448, 0, 4);
    m.halo_grain = number(r, env, 452, 0, 1);
    const float length = std::sqrt(shines[0] * shines[0] + shines[1] * shines[1] + shines[2] * shines[2]);
    map = r.ptr(holder, 0xb8);
    m.map = texture_handle(r, map, r.get<uint32_t>(holder, 0xc0), r.get<uint32_t>(holder, 128));
    r.ok = r.ok && m.map && length > 0.5f && length < 2;
    for (int i = 0; i < 3; ++i) {
        r.ok = r.ok && halo[i] >= 0 && halo[i] < 1e9f;
        m.direction[i] = light.direction[i];
        m.light_direction[i] = -shines[i] / length;
        m.color[i] = light.color[i] * gain;
        m.halo_color[i] = halo[i] * kLightInSky;
    }
    if (!r.ok) return false;
    if (end > 0) {                                     // light in the air around it, and in the clouds there
        const Texels t = texels(r, r.ptr(env, 384), kR8, 1);
        if (!r.ok) return false;
        for (size_t i = 0; i < m.halo.size(); ++i) m.halo[i] = *reinterpret_cast<const uint8_t*>(t.texel(static_cast<uint32_t>(i * (t.width - 1) / (m.halo.size() - 1)), 0, 1)) / 255.0f;
        m.halo_cosine = std::cos(std::min(end, 3.0f));
    }
    out = m;
    return true;
}

// The light around the sun, a cube map of the resource. It is copied once; a frame asks only whether it is still the same one.
struct GlowSource {
    Addr texture = 0;
    Texels level;                                      // the one of our size
    uint64_t face = 0;                                 // bytes from one face to the next
    uint64_t sum = 0;                                  // of some of its texels, from all over it: another place's map can lie at the same address, and is black in most places too
    bool operator==(const GlowSource& o) const { return texture == o.texture && level.at == o.level.at && sum == o.sum; }
};
bool find_glow(Addr texture, GlowSource& out) {
    constexpr uint32_t kSize = own::SkyGlow::kSize, kFloats = 0xf05;
    Reader r;
    GlowSource g;
    const Addr h = texture - 0xb0;
    if (texture < 0x10000 || r.get<uint32_t>(h, 0) != 0x49545242) return false;
    const auto format = r.get<uint32_t>(h, 0x1c), size = r.get<uint32_t>(h, 0x24), bytes = r.get<uint32_t>(h, 0x50);
    uint32_t block = 1u << (r.get<uint32_t>(h, 0x34) & 7), level = 0, width = size;
    if (!r.ok || format != kFloats || r.get<uint32_t>(h, 0x28) != size || size < 64 || size > 1024 || (size & (size - 1))) return false;
    for (; width > kSize; width /= 2) ++level;
    while (block > 1 && width / 8 <= block / 2) block /= 2;
    const Addr levels = r.ptr(h, 0x70), first = r.ptr(levels, 0);
    g.texture = texture;
    g.face = bytes / 6;
    g.level = {r.ptr(levels, 8 * level), width, width, format, block};
    const uint64_t need = uint64_t{(width / 8 + block - 1) / block} * (width * 4 / 64) * block * 512;
    if (!r.ok || g.level.at < first || g.level.at - first + need > g.face || !r.span(first, bytes)) return false;
    for (uint32_t i = 0; i < 6; ++i) g.sum = sum_of(g.level.at + g.face * i, need, g.sum);
    out = g;
    return true;
}
std::shared_ptr<const own::SkyGlow> glow_of(const GlowSource& g) {
    struct Held { GlowSource from; std::shared_ptr<const own::SkyGlow> map; };
    static std::mutex mutex;
    static std::array<Held, 8> held;                    // a view uses up to four while one sky becomes another: its own two, and two that light the place
    static uint32_t next = 0;
    {
        std::lock_guard<std::mutex> lk(mutex);
        for (const Held& h : held)
            if (h.map && h.from == g) return h.map;
    }
    constexpr uint32_t kSize = own::SkyGlow::kSize;
    auto map = std::make_shared<own::SkyGlow>();
    map->texels.resize(kSize * kSize * 6);
    if (!guarded([&] {
            uint32_t* to = map->texels.data();
            const uint32_t finer = kSize / g.level.width;               // a smaller one is enlarged
            for (uint32_t face = 0; face < 6; ++face)
                for (uint32_t y = 0; y < kSize; ++y)
                    for (uint32_t x = 0; x < kSize; x += 4, to += 4) {                 // four lie together
                        uint32_t from[4];
                        std::memcpy(from, reinterpret_cast<const void*>(g.level.texel(x / finer & ~3u, y / finer, 4) + g.face * face), sizeof from);
                        for (uint32_t i = 0; i < 4; ++i) to[i] = from[(x + i) / finer & 3];
                    }
        })) return nullptr;
    // A texel that is infinite or not a number would spread over the picture.
    for (uint32_t& v : map->texels)
        if ((v & 0x7c0) == 0x7c0 || (v & 0x3e0000) == 0x3e0000 || (v & 0xf8000000) == 0xf8000000) v = 0;
    std::lock_guard<std::mutex> lk(mutex);
    held[next++ % held.size()] = {g, map};
    return map;
}

// What the sky's reading gives besides the sky.
struct SkySeen {
    bool plain = false;                                // it has no colours of its own
    own::Ramp spare;
    bool clouds = true, moon = true, glow = true;      // false: there is one that could not be read
    Addr cloud_map = 0, moon_map = 0;
    GlowSource sources[2];                             // texture 0: none
};
bool read_sky(const Frame& f, const own::ToneCurve& tone, own::Sky& out, SkySeen& seen) {
    Reader r;
    own::Sky& s = out;
    const Addr env = f.environment, light = r.ptr(f.settings, 8);
    if (r.get<uint8_t>(env, 381) != 1 || !(r.get<uint8_t>(env, 157) & 1)) {
        if (!r.ok) return false;
        s.ramp.assign(2, {0, 0, 0});                   // the game's sky shader has a variant for it, which writes black
        seen.plain = true;
        return true;
    }
    const float seen_part = setting(r, r.ptr(f.settings, 0), 256, 0, 1);
    if (r.ok && seen_part == 0) {                      // a place inside: what is behind its openings is black
        s.ramp.assign(2, {0, 0, 0});
        return true;
    }
    const Mix mix = read_mix(r, env);
    if (!r.ok) return false;
    read_mixed_ramp(r, env, kSeenRamp, mix, s.ramp, seen.spare);
    const float level = sky_level(r, f), saturation = mix.saturation * (1 + setting(r, light, 920, -1, 10));
    // Stops by height: one value from `low` down, another from `high` up.
    const ByHeight stops = by_height(r, light, 1160, -24, 24);
    if (!r.ok) return false;
    // The light around the sun comes to the ramp before the saturation is changed. Then that is left for the picture.
    const bool glows = (mix.part[0] * mix.glow[0] > 0 && r.get<uint8_t>(env, kSeenGlow + 16) == 1) ||
                       (mix.part[1] * mix.glow[1] > 0 && r.get<uint8_t>(env, kSeenGlow + 40) == 1);
    if (glows) s.saturation = saturation;
    s.around.resize(s.ramp.size());
    for (size_t i = 0; i < s.ramp.size(); ++i) {
        const float y = 1 - 2 * (static_cast<float>(i) + 0.5f) / static_cast<float>(s.ramp.size());
        const float gain = level * std::exp2(stops.below + (stops.above - stops.below) * std::clamp((y - stops.low) / std::max(stops.high - stops.low, 1e-4f), 0.0f, 1.0f));
        const Color stored = s.ramp[i];
        s.around[i] = saturate(stored, saturation, tone);
        s.ramp[i] = glows ? own::turned(own::to_working(tone), stored) : s.around[i];
        for (float& v : s.ramp[i]) v *= gain;
    }
    // The light around the sun gets the same.
    s.glow_stops[0] = stops.below;
    s.glow_stops[1] = stops.above;
    s.glow_height[0] = stops.low;
    s.glow_height[1] = stops.high;
    for (int i = 0; i < 2; ++i) {
        Reader g;
        const uint32_t at = kSeenGlow + 24 * i;
        s.glow_gain[i] = mix.part[i] * mix.glow[i] * level;
        if (!(s.glow_gain[i] > 0) || g.get<uint8_t>(env, at + 16) != 1) continue;
        const Addr texture = g.ptr(env, at);
        seen.glow &= g.ok && find_glow(texture, seen.sources[i]);
    }
    // The sun is one of the environment's named lights. Without it the sky is still right.
    Reader u;
    const bool seen_lights = u.get<uint8_t>(env, 383) == 1 && setting(u, u.ptr(f.settings, 0), 96, -1e6f, 1e6f) != 0 && u.ok;
    NamedLight sun;
    const bool bright = seen_lights && read_light(env, kSun, sun) && shows(sun);
    if (bright) {
        for (int k = 0; k < 3; ++k) {
            s.sun_direction[k] = sun.direction[k];
            s.sun_color[k] = sun.color[k] * kLightInSky;
        }
        s.sun_size = kSunSize;
    } else if (seen_lights) {
        seen.moon = read_moon(f, s.moon, seen.moon_map);
    }
    seen.clouds = read_clouds(f, tone, bright, s.clouds, seen.cloud_map);
    return true;
}

// The light of this moment that the light cubes of a place are made with: the first of the environment's two sets of colours, which has the same fields as
// the second. sources: the cube maps of the light around the sun, 0 where there is none.
bool read_cube_light(Addr env, Addr settings, own::LightCubes& out, own::Ramp& spare, GlowSource (&sources)[2]) {
    Reader r;
    const Addr set = env - kFirstSet, seen = r.ptr(settings, 0), light = r.ptr(settings, 8);
    NamedLight sun;
    // In the world the moon takes the sun's place when that is below the horizon.
    const bool by_sun = read_light(env, kSun, sun) && sun.risen;
    if (!r.ok || (!by_sun && !read_light(env, kMoon, sun))) return false;
    const float gain = kLightInSky * setting(r, seen, 96, 0, 1e3f) * std::exp2(setting(r, light, 520, -24, 24));
    for (int i = 0; i < 3; ++i) {
        out.sun[i] = sun.world[i] * gain;
        r.ok = r.ok && out.sun[i] >= 0 && out.sun[i] < 1e9f;
    }
    out.sky = number(r, env, 376, 0, 1e6f) / 100 * setting(r, seen, 176, 0, 1e3f) * std::exp(setting(r, light, 680, -24, 24));
    out.sky_saturation = 1 + setting(r, light, 760, -1, 10);
    const Mix mix = read_mix(r, set);
    for (int i = 0; i < 2; ++i) r.ok = r.ok && (!(mix.part[i] > 0) || r.get<uint8_t>(set, kSeenRamp + 24 * i + 16) == 1);
    if (!r.ok) return false;
    read_mixed_ramp(r, set, kSeenRamp, mix, out.ramp, spare);
    out.saturation = mix.saturation;
    for (int i = 0; i < 2 && r.ok; ++i) {
        const uint32_t at = kSeenGlow + 24 * i;
        const float glow = mix.part[i] * mix.glow[i];
        if (!(glow > 0) || r.get<uint8_t>(set, at + 16) != 1) continue;
        if (!find_glow(r.ptr(set, at), sources[i])) return false;
        out.glow_gain[i] = glow;
    }
    return r.ok && !out.ramp.empty();
}

// Why there is no fog from a scene that has some. The first of each is logged with what was read.
enum class NoFog : uint32_t { None, OtherSource, Settings, Ramp, Curve, Count };
constexpr const char* kNoFog[] = {"", "it has colours of an unknown source",
                                  "a setting could not be read or makes no sense", "its colours could not be read", "its curve could not be read"};
static_assert(std::size(kNoFog) == static_cast<size_t>(NoFog::Count));
struct FogSeen {
    float start = 0, end = 0;
    uint32_t source = 0;
    bool layer = false, origin = false, relative = false;
    Texels texels;                                     // of the texture that failed
};

// The fog's share of the environment's colours, brightened by the direction's height. The fog's own saturation is not in them (Fog::own_saturation).
Texels read_fog_ramp(Reader& r, const Frame& f, float level, const own::ToneCurve& tone, own::Ramp& out, own::Ramp& spare) {
    constexpr float kDegree = 3.14159265f / 180;
    const Addr env = f.environment;
    const Mix mix = read_mix(r, env);
    const float above = number(r, env, 544, -24, 24), below = number(r, env, 548, -24, 24);
    const float high = std::sin((90 - number(r, env, 552, -180, 180)) * kDegree), low = std::sin(number(r, env, 556, -180, 180) * kDegree);
    if (!r.ok) return {};
    const Texels t = read_mixed_ramp(r, env, kSeenFogRamp, mix, out, spare);
    if (!r.ok) return t;
    for (size_t i = 0; i < out.size(); ++i) {
        const float y = std::max(1 - 2 * (static_cast<float>(i) + 0.5f) / static_cast<float>(out.size()), 0.0f);
        const float gain = level * std::exp2(below + (above - below) * std::clamp((y - low) / std::max(high - low, 1e-4f), 0.0f, 1.0f));
        out[i] = saturate(out[i], mix.saturation, tone);
        for (float& v : out[i]) v *= gain;
    }
    return t;
}

// The one colour that the settings give to a fog.
Color fog_color(Reader& r, const Frame& f, Addr p, const own::ToneCurve& tone, bool in_box, bool& relative) {
    const auto c = colour(r, p, 432);
    // Its light is an EV, or as it is shown: stops over the view's first exposure, for EV 0. The game does not divide the box's by that one.
    relative = (r.get<uint8_t>(p, r.get<uint8_t>(p, 610) ? 609 : 640) & 1) != 0;
    const float gain = relative ? std::exp2(setting(r, p, 688, -40, 40)) / (in_box ? 1 : number(r, f.view, 4, 1e-6f, 1e6f)) : std::exp2(setting(r, p, 536, -40, 40) - 3) / 100;
    if (!r.ok) return {};
    const Color light = {c[0] * gain, c[1] * gain, c[2] * gain};
    return tone.wide ? own::turned(own::kBt709ToBt2020, light) : light;   // from BT.709 with P3 textures too
}

// The fog's box with air of its own. It has the one colour of the settings, whatever colours the fog around it has. False: it can not be read, and the fog around it is everywhere.
bool read_fog_box(const Frame& f, const own::ToneCurve& tone, own::Fog::Box& out) {
    Reader r;
    own::Fog::Box b;
    const Addr p = r.ptr(f.settings, 104);
    const auto three = [&](uint32_t flag, float lowest, float (&to)[3], float scale) {
        const auto v = r.get<std::array<float, 3>>(p, r.get<uint8_t>(p, flag) ? flag - 16 : flag + 48);
        for (int i = 0; i < 3; ++i) {
            r.ok = r.ok && v[i] >= lowest && v[i] < 1e7f;
            to[i] = v[i] * scale;
        }
    };
    three(1552, -1e7f, b.middle, 1);
    three(1680, 0, b.half, 0.5f);
    three(1808, 0, b.margin, 1);
    b.start = setting(r, p, 1912, -1e6f, 1e6f);
    b.end = setting(r, p, 1992, -1e6f, 1e7f);
    b.power = setting(r, p, 2072, 0.001f, 100);
    const Color c = fog_color(r, f, p, tone, true, b.as_shown);
    if (!r.ok) return false;
    std::copy(c.begin(), c.end(), b.color);
    b.on = true;
    out = b;
    return true;
}

NoFog read_fog(const Frame& f, const own::ToneCurve& tone, own::Fog& out, FogSeen& seen, own::Ramp& spare) {
    Reader r;
    own::Fog& g = out;
    const Addr p = r.ptr(f.settings, 104), light = r.ptr(f.settings, 8), env = f.environment;
    const auto option = [&](uint32_t flag) { return (r.get<uint8_t>(p, r.get<uint8_t>(p, flag) ? flag - 1 : flag + 30) & 1) != 0; };
    // 0: it has the colours of the cube with the soft light of the whole place, which the lighting has too. 1: one colour, 2: the sky's.
    seen.source = r.get<uint32_t>(p, r.get<uint8_t>(p, 768) ? 764 : 800);
    seen.layer = option(1442);                         // a second one inside a box: read_fog_box
    seen.origin = option(1242);
    g.start = seen.start = setting(r, p, 168, -1e6f, 1e6f);
    g.end = seen.end = setting(r, p, 248, -1e6f, 1e7f);
    if (!r.ok) return NoFog::Settings;
    if (seen.source > 2) return NoFog::OtherSource;
    if (seen.origin) {
        const auto o = r.get<std::array<float, 3>>(p, r.get<uint8_t>(p, 1344) ? 1328 : 1392);
        for (int i = 0; i < 3; ++i) {
            r.ok = r.ok && std::abs(o[i]) < 1e7f;
            g.origin[i] = o[i];
        }
        g.has_origin = true;
    }
    g.power = setting(r, p, 328, 0.001f, 100);
    g.saturation = 1 + setting(r, p, 928, -1, 10);
    g.brightness = std::exp2(setting(r, p, 1008, -24, 24));
    g.extra_saturation = setting(r, p, 1088, -1, 10);
    g.extra_stops = setting(r, p, 1168, -24, 24);

    if (!r.ok) return NoFog::Settings;
    g.of_place = seen.source == 0;
    if (seen.source == 1) {
        const Color c = fog_color(r, f, p, tone, false, seen.relative);
        if (!r.ok) return NoFog::Settings;
        g.ramp.assign(2, c);
        g.as_shown = seen.relative;
    } else if (seen.source == 2) {
        g.own_saturation = 1 + (r.get<uint8_t>(p, 848) == 1 ? number(r, p, 844, -1, 10) : setting(r, light, 920, -1, 10));
        seen.texels = read_fog_ramp(r, f, std::exp2(setting(r, light, 840, -24, 24)), tone, g.ramp, spare);   // without the rest of sky_level
        if (!r.ok) return NoFog::Ramp;
        Reader u;                                      // the fog does without it
        if (const float level = veil_level(u, f); u.ok) g.over_cloth = level;
    }
    // Most places have a curve of three values. Others have one value for all three.
    const Addr curve_at = r.ptr(env, 560);
    const bool single = r.ok && r.get<uint32_t>(curve_at - 0xb0, 0x1c) == kR8;
    const Texels curve = seen.texels = texels(r, curve_at, single ? kR8 : kRgba16Float, single ? 1 : 8);
    if (!r.ok) return NoFog::Curve;
    g.curve.resize(curve.width);
    for (uint32_t x = 0; x < curve.width; ++x) {
        if (single) {
            g.curve[x].fill(*reinterpret_cast<const uint8_t*>(curve.texel(x, 0, 1)) / 255.0f);
            continue;
        }
        std::array<uint16_t, 3> h;
        std::memcpy(h.data(), reinterpret_cast<const void*>(curve.texel(x, 0, 8)), sizeof h);
        for (int i = 0; i < 3; ++i) g.curve[x][i] = from_half(r, h[i]);
    }
    return r.ok ? NoFog::None : NoFog::Curve;
}

// Fog by height, from its pass's own settings.
bool read_height_fog(const Frame& f, const own::ToneCurve& tone, own::HeightFog& out, own::Ramp& spare, uint32_t& source) {
    Reader r;
    own::HeightFog& g = out;
    const Addr p = f.height_fog;
    const auto v = r.get<std::array<float, 14>>(p, 80);
    source = r.get<uint32_t>(p, 136);
    for (const float x : v) r.ok = r.ok && std::abs(x) < 1e7f;
    if (!r.ok || source > 2) return false;             // as the source in read_fog
    g.full = v[0];
    g.none = v[1];
    g.power = std::clamp(v[2], 0.001f, 100.0f);
    g.start = v[3];
    g.end = v[4];
    g.saturation = v[6];
    g.brightness = v[7];
    g.extra_saturation = v[8];
    g.extra_stops = std::clamp(v[9], -24.0f, 24.0f);
    g.most = std::clamp(v[13], 0.0f, 1.0f);
    g.over_sky = r.get<uint8_t>(p, 140) == 0;          // the setting is a mask that keeps the fog off the sky
    const Addr group = r.ptr(f.settings, 112);
    g.to_ground = (r.get<uint8_t>(group, r.get<uint8_t>(group, 1234) ? 1233 : 1264) & 1) != 0;
    const Texels curve = texels(r, r.ptr(p, 160), kR8, 1);
    if (!r.ok) return false;
    const auto level = [&](uint32_t x) { return *reinterpret_cast<const uint8_t*>(curve.texel(std::min(x, curve.width - 1), 0, 1)) / 255.0f; };
    for (uint32_t i = 0, last = static_cast<uint32_t>(g.curve.size()) - 1; i <= last; ++i) {
        const uint32_t x = i * (curve.width - 1);          // in parts of `last`
        g.curve[i] = std::lerp(level(x / last), level(x / last + 1), static_cast<float>(x % last) / static_cast<float>(last));
    }
    g.of_place = source == 0;
    if (source != 1) g.own_saturation = std::max(v[5], 0.0f);
    if (g.of_place) return true;
    if (source == 2) {
        read_fog_ramp(r, f, sky_level(r, f), tone, g.ramp, spare);
        return r.ok;
    }
    auto c = r.get<std::array<float, 3>>(p, 64);       // in the space the picture is made in
    // v[12] is 1 / the view's first exposure already.
    g.as_shown = r.get<uint8_t>(p, 141) == 1;
    const float gain = g.as_shown ? std::exp2(std::clamp(v[11], -40.0f, 40.0f)) * v[12] : std::exp2(std::clamp(v[10], -40.0f, 40.0f) - 3) / 100;
    for (float& x : c) {
        r.ok = r.ok && x >= -1e5f && x <= 1e5f;
        x *= gain;
    }
    if (!r.ok) return false;
    g.ramp.assign(2, c);
    return true;
}

// The sky's light over the edges of far things. Its pass is there only where there is some of it.
bool read_rim(const Frame& f, own::SkyRim& out) {
    Reader r;
    own::SkyRim g;
    const Addr p = r.ptr(f.settings, 296);
    g.amount = std::min(setting(r, p, 96, 0, 1e3f), 1.0f);
    g.gain = std::exp2(setting(r, p, 176, -24, 24));
    g.start = setting(r, p, 256, -1e6f, 1e7f);
    g.end = setting(r, p, 336, -1e6f, 1e7f);
    float sum = 0;
    for (uint32_t i = 0; i < 4; ++i) sum += g.weights[i] = setting(r, p, 416 + 80 * i, -1e3f, 1e3f);
    g.of_picture = (r.get<uint8_t>(p, r.get<uint8_t>(p, 730) ? 729 : 760) & 1) != 0;
    // A place can say that it has no sky while one is drawn. Its far edges get dark then.
    // The game's light ends at the lower edge of the sheet in the opening, in a line over the ground where the sheet ends above it. Its light is narrow at 4K,
    // and the line faint; ours is as wide as on a TV, and the line was not. The height is a guess.
    if (g.of_picture) g.foot = 0.5f;
    if (!g.of_picture) g.gain *= setting(r, r.ptr(f.settings, 0), 176, 0, 1);
    if (!r.ok) return false;
    if (sum > 0)
        for (float& w : g.weights) w /= sum;
    out = g;
    return true;
}

// Colour that flows in from one side, and dark edges. Their colours are stored ones.
bool read_wash(const Frame& f, const own::ToneCurve& tone, own::Wash& wash, own::Edges& edges) {
    Reader r;
    const Addr p = r.ptr(f.settings, 192), q = r.ptr(f.settings, 184);
    const auto on = [&](Addr at) { return (r.get<uint8_t>(at, r.get<uint8_t>(at, 90) ? 89 : 120) & 1) != 0; };
    const auto stored = [&](Addr at, uint32_t flag, float (&to)[3]) {
        const auto c = own::turned(tone.wide ? own::kBt709ToBt2020 : own::kNoChange, colour(r, at, flag));   // from BT.709 with P3 textures too
        std::copy(c.begin(), c.end(), to);
    };
    own::Wash w;
    own::Edges e;
    if (on(p)) {
        w.amount = std::max(setting(r, p, 376, -1e3f, 1e3f), 0.0f);
        stored(p, 272, w.color);
        w.angle = setting(r, p, 456, -1e4f, 1e4f) * 3.14159265f / 180;
        w.middle[0] = setting(r, p, 536, -1e3f, 1e3f);
        w.middle[1] = setting(r, p, 616, -1e3f, 1e3f);
        w.reach = setting(r, p, 696, -1e3f, 1e3f);
        w.softness = setting(r, p, 776, 0, 1e3f);
        if (!(w.reach > 0)) w.amount = 0;
    }
    e.on = on(q);
    if (e.on) {
        stored(q, 192, e.color);
        e.end = setting(r, q, 296, -1e3f, 1e3f);
        e.width = setting(r, q, 376, 0, 1e3f);
        e.power = setting(r, q, 456, 0, 1e3f);
        e.middle[0] = setting(r, q, 536, -1e3f, 1e3f);
        e.middle[1] = setting(r, q, 616, -1e3f, 1e3f);
        e.round = setting(r, q, 696, -1e3f, 1e3f);
    }
    if (!r.ok) return false;
    wash = w;
    edges = e;
    return true;
}

std::atomic<uint32_t> g_reads{0}, g_failed[20], g_plain_sky{0}, g_other_fog{0}, g_height_fog{0}, g_unknown_view{0}, g_no_clouds{0}, g_no_moon{0}, g_no_glow{0};

// The latest settings of each view the game draws. A view has settings of its own, whose address tells it from the others.
// What a view's next graph needs of the last one, for its exposure and nothing else: no settings go from one graph to another.
struct ViewBefore {
    Addr view = 0;
    int64_t time = 0;                                  // ns
    uint32_t starts = 0;                               // own::Exposure::starts
    uint32_t away = 0;                                 // g_away then
    double clock = 0;                                  // own::Exposure::clock
    std::shared_ptr<const own::Exposure> began;        // of the last graph with which the eye began anew
};
std::mutex g_views_mutex;
std::array<ViewBefore, 8> g_views;
// While the game's own picture is wanted nothing is read here, and the game's eye goes on. After more than a moment of it ours has nothing to go on from.
std::atomic<int64_t> g_left{0};                        // since when. 0: ours is wanted
uint32_t g_away = 0;                                   // how often that was longer than kMoment. Under g_views_mutex
constexpr int64_t kMoment = 1'000'000'000;
// The graphs that run on this thread, each with all that was read at its start: a scene never gets a piece of another graph. A graph starts, has its depth pass
// and ends on one thread, so nobody else asks for them. own_graph_over frees them; the room is for some that nobody saw the end of.
struct Start {
    Addr graph = 0;                                     // 0: free
    uint64_t number = 0;                                // the least: started before all others
    uint32_t hooked = 0;                                // g_hooked at that time. Another one now: it is free
    uint32_t frame = 0;                                 // own::frame_number() then, as own_view_start has it
    bool cut_short = false;                             // the game gave memory back meanwhile
    std::shared_ptr<const own::Effects> effects;        // null: not read, or of a kind that is not read
    own::PlantPushes pushes;
};
thread_local std::array<Start, 8> t_starts;
thread_local uint64_t t_started = 0;
std::atomic<uint32_t> g_hooked{1}, g_heard{0};          // counts each time the hooks are put in or taken out; the last such time in which a graph started
thread_local uint32_t t_hooked = 0;                     // what g_hooked was when the hook's call that runs on this thread began. 0: none runs

int64_t now_ns() { return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
Start* start_of(Addr graph) {
    const auto s = std::ranges::find(t_starts, graph, &Start::graph);
    return graph && s != t_starts.end() && s->hooked == g_hooked.load(std::memory_order_relaxed) ? &*s : nullptr;
}
// What the last graph at this address had is gone. Without a free place the one that started first goes.
void note_start(Addr graph, bool cut_short) {
    const uint32_t hooked = t_hooked ? t_hooked : g_hooked.load(std::memory_order_relaxed);
    for (Start& s : t_starts)
        if (s.graph == graph || s.hooked != hooked) s = {};
    *std::ranges::min_element(t_starts, {}, &Start::number) = {graph, ++t_started, hooked, own::frame_number(), cut_short, nullptr, {}};
    for (uint32_t heard = g_heard.load(std::memory_order_relaxed); heard < hooked && !g_heard.compare_exchange_weak(heard, hooked, std::memory_order_relaxed);) {}
}

// What a graph's start gives besides the settings themselves.
struct Seen {
    uint32_t failed = 0;                               // a bit for each of g_failed
    float brighter = 1, darker = 1, first_exposure = 0;
    float step = -1;                                   // own::Exposure::step
    bool at_once = false;                              // the game takes the new brightness at once: a cut, a new place, another kind of view
    NoFog no_fog = NoFog::None;
    FogSeen fog;
    bool no_box = false;                               // the fog's second layer could not be read
    SkySeen sky;
    uint32_t height_source = 0;
    Addr painting[2] = {};                              // the painting's two texture objects
};
void read_all(const Frame& f, own::Effects& e, Seen& s) {
    const auto group = [&](int i, bool ok) { s.failed |= !ok ? 1u << i : 0; return ok; };
    group(0, read_tone(f, e.tone));
    group(1, read_bloom(f, e.tone.white, e.bloom));
    if (own::part_enabled("smooth")) {                 // what only that part draws
        group(13, read_lens(f, e.lens));
        group(14, read_sharpness(f, e.sharpness));
        group(15, read_shutter(f, e.shutter));
        group(16, read_streaks(f, e.streaks));
        group(17, read_soften(f, e.soften));
        group(18, read_time_back(f, e.time_back));
        group(19, read_soft_glow(f, 144, e.people_glow));
    }
    if (!group(2, read_exposure(f, e.exposure, s.brighter, s.darker))) e.exposure = {};
    if (f.has(kBuildLut)) group(3, read_grade(f, e.grade));
    if (f.has(kSky) && !group(4, f.environment && read_sky(f, e.tone, e.sky, s.sky))) {
        e.sky = {};
        e.sky.unread = true;
    }
    if (f.has(kFog) && !group(5, (s.no_fog = read_fog(f, e.tone, e.fog, s.fog, s.sky.spare)) == NoFog::None)) e.fog = {};
    if (e.fog.on() && s.fog.layer) s.no_box = !read_fog_box(f, e.tone, e.fog.box);
    if (f.height_fog && !group(6, read_height_fog(f, e.tone, e.height_fog, s.sky.spare, s.height_source))) e.height_fog = {};
    group(8, read_wash(f, e.tone, e.wash, e.edges));
    group(9, read_old_looks(f, e.old_photo, e.negative));
    group(10, read_soft_glow(f, 136, e.soft_glow));
    group(11, read_haze(f, e.haze));
    group(12, read_painting(f, e.painting, s.painting));
    if (f.has(kSkyRim)) group(7, read_rim(f, e.rim));
    Reader r;
    s.first_exposure = r.get<float>(f.view, 4);
    s.at_once = r.get<uint8_t>(f.view, 88) == 1 && r.ok;
    // The clock has what it went on by, in frames of 1/59.94 s: with its limits, its tempo, and 0 in a pause.
    Reader clock;
    const float step = clock.get<float>(clock.ptr(kMain + own_addresses().kStepClock, 0), 0xa0) / 59.94f;
    if (clock.ok && step >= 0 && step < 1) s.step = step;
}

void graph_start(::Ctx* c, uint64_t, void*) {
    if (!own::wanted()) return own_left_to_the_game();
    // The hooks can be taken out while this runs: what it notes is of the time before that.
    const struct Entered {
        Entered() { t_hooked = g_hooked.load(std::memory_order_relaxed); }
        ~Entered() { t_hooked = 0; }
    } entered;
    const auto t0 = std::chrono::steady_clock::now();
    try {
        own_read_effects(c->x[0], c->x[3]);
        own::PlantPushes mine;
        if (pushes::graph_start(mine)) own_keep_pushes(c->x[0], mine);
        else note_start(c->x[0], true);
    } catch (const std::exception& e) {                // no memory for them
        note_start(c->x[0], true);
        static std::atomic<uint32_t> failed{0};
        if (const uint32_t n = ++failed; n == 1 || n % 1000 == 0) own::say_quietly([&] { NXLOG_W(kTag, "the settings of a picture are lost (%u times): %s", n, e.what()); });
    }
    graph_start_ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
    ++graph_starts;
}
uint32_t g_hook = 0, g_push_hook = 0;
void keep(Addr graph, Addr view, std::shared_ptr<own::Effects> e, const Seen& s) {
    std::lock_guard<std::mutex> lk(g_views_mutex);
    ViewBefore* to = &g_views[0];
    for (ViewBefore& v : g_views) {
        if (v.view == view) { to = &v; break; }
        if (v.time < to->time) to = &v;                // the one that was not used for the longest time
    }
    const int64_t now = now_ns();
    if (const int64_t left = g_left.exchange(0, std::memory_order_relaxed); left && now - left > kMoment) ++g_away;
    const bool known = to->view == view;
    double clock = known ? to->clock : 0;
    // The view has the shares that this picture goes.
    if (const float step = s.step; step >= 0) {
        e->exposure.step = step;
        e->exposure.clock = clock += step;             // counted, as starts: a picture that is never drawn loses no time
        if (step > 1e-4f && s.brighter < 0.95f && s.darker < 0.95f) {
            e->exposure.brighter_speed = std::min(-std::log(1 - s.brighter) / step, 20.0f);
            e->exposure.darker_speed = std::min(-std::log(1 - s.darker) / step, 20.0f);
        }
    }
    // The eye's own story, in few lines: its marks, its curves, and whether its clock goes.
    struct Told { Addr view; float numbers[6]; bool goes; };
    static Told told{};                                // under g_views_mutex
    const auto end = [](const std::vector<float>& v, bool last) { return v.empty() ? 0.0f : last ? v.back() : v.front(); };
    const own::Exposure& x = e->exposure;
    const Told is = {view, {end(x.lift, false), end(x.lift, true), end(x.people.lift, false), end(x.people.lift, true), x.offset, x.people.offset}, s.step > 0};
    if (s.at_once || is.view != told.view || is.goes != told.goes || !std::equal(std::begin(is.numbers), std::end(is.numbers), told.numbers)) {
        told = is;
        own::say_quietly([&] {
            NXLOG_D(kTag, "eye of view %llx%s, mode %u: curve %.3f to %.3f, people's %.3f to %.3f, offsets %.3f %.3f, step %.5f s, clock %.3f s, at %.2f %.2f %.2f", static_cast<unsigned long long>(view),
                    s.at_once ? ", at once" : "", x.mode, is.numbers[0], is.numbers[1], is.numbers[2], is.numbers[3], x.offset, x.people.offset, s.step, clock, x.position[0], x.position[1], x.position[2]);
        });
    }
    e->view = view;
    const bool anew = s.at_once || (known && to->away != g_away);
    const uint32_t starts = (known ? to->starts : 0) + anew;   // counted: a frame that is never drawn loses none
    e->exposure.starts = starts;
    if (known && !anew) e->eye_began = to->began;
    *to = {view, now, starts, g_away, clock, e->eye_began ? e->eye_began : std::make_shared<const own::Exposure>(e->exposure)};
    if (Start* of = start_of(graph)) of->effects = std::move(e);
}
}  // namespace

void own_read_effects(Addr graph, Addr argument) {
    if (!own::part_enabled("effects")) return note_start(graph, false);
    const uint32_t faults_before = faults();
    note_start(graph, true);                           // until all of it was read
    Frame f;
    bool scene = false;
    if (!guarded([&] { scene = find_frame(graph, argument, f); })) return;
    if (!scene) return note_start(graph, false);
    auto e = std::make_shared<own::Effects>();
    e->glow_as_drawn = own::glow_as_drawn();
    Seen seen;
    if (!guarded([&] { read_all(f, *e, seen); })) return;
    // Kinds that are not read yet are counted apart, so that a real failure shows.
    const bool other_fog = seen.no_fog == NoFog::OtherSource || (seen.no_fog == NoFog::None && seen.no_box);
    if (other_fog) seen.failed &= ~(1u << 5);
    g_plain_sky += seen.sky.plain;
    g_other_fog += other_fog;
    for (size_t i = 0; i < std::size(g_failed); ++i) g_failed[i] += seen.failed >> i & 1;
    g_height_fog += f.has(kHeightFog);
    g_no_clouds += !seen.sky.clouds;
    g_no_moon += !seen.sky.moon;
    if (e->sky.clouds.map && own_texture_seen) own_texture_seen(e->sky.clouds.map, seen.sky.cloud_map);
    if (e->sky.moon.map && own_texture_seen) own_texture_seen(e->sky.moon.map, seen.sky.moon_map);
    if (e->painting.cracks && own_texture_seen) {
        own_texture_seen(e->painting.cracks, seen.painting[0]);
        own_texture_seen(e->painting.canvas, seen.painting[1]);
    }
    for (int i = 0; i < 2 && !e->sky.ramp.empty(); ++i) {
        if (!seen.sky.sources[i].texture) continue;
        e->sky.glow[i] = glow_of(seen.sky.sources[i]);
        seen.sky.glow &= e->sky.glow[i] != nullptr;
    }
    g_no_glow += !seen.sky.glow;
    e->sky.partly = !(seen.sky.clouds && seen.sky.moon && seen.sky.glow);
    if (own::part_enabled("particles")) e->particles = own_read_particles(argument, f.settings);
    if (faults() != faults_before) return;             // the light around the sun, particles or one of their meshes
    note_start(graph, false);
    const auto& exposure = e->exposure;
    if (exposure.missing_zone) {
        static std::atomic_flag logged{};
        if (!logged.test_and_set()) NXLOG_W(kTag, "exposure fallback: missing meter zone, weighting both kinds of rooms");
    }
    if (exposure.mode > 5 || (exposure.by_light && exposure.slope != 0 && !exposure.spot)) {
        static std::atomic_flag logged{};
        if (!logged.test_and_set())
            NXLOG_W(kTag, "exposure fallback: %s (mode %u), using %s", exposure.mode > 5 ? "unknown mode" : "invalid meter target",
                    exposure.mode, exposure.by_light ? "open ground" : "picture");
    }
    keep(graph, f.view, e, seen);
    if (seen.no_fog != NoFog::None) {
        static std::atomic<uint32_t> logged{0};
        const uint32_t bit = 1u << static_cast<uint32_t>(seen.no_fog);
        const FogSeen& g = seen.fog;
        if (!(logged.fetch_or(bit) & bit))
            NXLOG_W(kTag, "a scene's fog is left out: %s (source %u, second layer %d, other origin %d, %.1f to %.1f; texture format 0x%x, %ux%u)",
                    kNoFog[static_cast<uint32_t>(seen.no_fog)], g.source, g.layer, g.origin, g.start, g.end, g.texels.format, g.texels.width, g.texels.height);
    }
    if (const uint32_t n = ++g_reads; n == 1 || n % 300 == 0) {
        NXLOG_I(kTag,
                "picture: read %u times, failed tone %u bloom %u exposure %u grading %u; curve %.2f %.2f %.2f %.2f white %.2f peak %.2f x %.0f nits wide %d; "
                "bloom %.3f above %.2f knee %.2f; EV %.2f to %.2f slope %.2f bias %.2f offset %.2f speeds %.2f %.2f (the game's own exposure %.4g), %s, %zu steps of lift, people's own %d with %zu, offset %.2f, contrast of bright parts %.2f; graded %d",
                n, g_failed[0].load(), g_failed[1].load(), g_failed[2].load(), g_failed[3].load(), e->tone.contrast, e->tone.start, e->tone.length,
                e->tone.toe, e->tone.white, e->tone.peak, e->tone.nits, e->tone.wide, e->bloom.strength, e->bloom.threshold, e->bloom.knee,
                e->exposure.min_ev, e->exposure.max_ev, e->exposure.slope, e->exposure.bias, e->exposure.offset, e->exposure.brighter_speed,
                e->exposure.darker_speed, seen.first_exposure, exposure.slope == 0 ? "fixed" : exposure.by_light ? "by the light" : "by the picture",
                exposure.lift.size(), exposure.people.on, exposure.people.lift.size(), exposure.people.offset, exposure.bright_contrast, e->grade.on);
        NXLOG_I(kTag, "lens: failed %u, sharp at %.2f m, far away %.4f of the largest blur, near side %d", g_failed[13].load(), e->lens.distance, e->lens.size, e->lens.front);
        NXLOG_I(kTag, "sharpening after the upscaler: failed %u, %.2f", g_failed[14].load(), e->sharpness);
        NXLOG_I(kTag, "motion blur: failed %u, open for %.5f s, %u points, a frame of %.1f ms; streaks: failed %u, strength %.2f; soft picture: failed %u, radius %.2f; time turned back: failed %u, %.2f; soft glow over people: failed %u, %.2f with contrast %.2f", g_failed[15].load(), e->shutter.open,
                e->shutter.points, e->shutter.frame * 1000, g_failed[16].load(), e->streaks.strength, g_failed[17].load(), e->soften.radius,
                g_failed[18].load(), e->time_back.progress, g_failed[19].load(), e->people_glow.amount, e->people_glow.contrast);
        const auto& s = e->sky;
        const auto top = s.ramp.empty() ? std::array<float, 3>{} : s.ramp.front(), horizon = s.ramp.empty() ? top : own::at(s.ramp, 0.5f),
                   haze = e->fog.ramp.empty() ? std::array<float, 3>{} : own::at(e->fog.ramp, 0.5f);
        NXLOG_I(kTag,
                "sky: failed %u, without colours of its own %u, %zu rows, straight up %.0f %.0f %.0f, horizon %.0f %.0f %.0f, sun %d to (%.2f %.2f %.2f); fog: failed %u, of a kind not known or without the box it has %u, "
                "source %u, %zu rows, %.0f to %.0f, relative %d, level %.4g %.4g %.4g; frames with height fog %u, failed %u (source %u), now complete at height %.1f, none at %.1f; views without settings %u",
                g_failed[4].load(), g_plain_sky.load(), s.ramp.size(), top[0], top[1], top[2], horizon[0], horizon[1], horizon[2], s.sun_size > 0, s.sun_direction[0],
                s.sun_direction[1], s.sun_direction[2], g_failed[5].load(), g_other_fog.load(), seen.fog.source, e->fog.ramp.size(), e->fog.start, e->fog.end, seen.fog.relative, haze[0], haze[1], haze[2], g_height_fog.load(), g_failed[6].load(), seen.height_source,
                e->height_fog.on() ? e->height_fog.full : 0.0f, e->height_fog.on() ? e->height_fog.none : 0.0f, g_unknown_view.load());
        NXLOG_I(kTag, "moon: failed %u, now %d to (%.2f %.2f %.2f), light %.1f %.1f %.1f; light around the sun: failed %u, now %.2f and %.2f", g_no_moon.load(), s.moon.size > 0,
                s.moon.direction[0], s.moon.direction[1], s.moon.direction[2], s.moon.color[0], s.moon.color[1], s.moon.color[2], g_no_glow.load(),
                s.glow[0] ? s.glow_gain[0] : 0.0f, s.glow[1] ? s.glow_gain[1] : 0.0f);
        const auto& rim = e->rim;
        NXLOG_I(kTag, "sky over far things: failed %u; now of the finished picture %d, amount %.2f from %.0f to %.0f, factor %.2f, sizes %.2f %.2f %.2f %.2f", g_failed[7].load(), e->rim.of_picture,
                rim.amount, rim.start, rim.end, rim.gain, rim.weights[0], rim.weights[1], rim.weights[2], rim.weights[3]);
        const auto& w = e->wash;
        const auto& b = e->edges;
        NXLOG_I(kTag, "colour from one side and dark edges: failed %u; now %.2f of %.3f %.3f %.3f, edges %d complete at %.2f, %.2f wide; old photograph and negative: failed %u, now %d and %.2f; soft glow: failed %u, now %.2f with contrast %.2f; hot air: failed %u, now %.4f from %.0f m; painting: failed %u, now %d", g_failed[8].load(), w.amount,
                w.color[0], w.color[1], w.color[2], b.on, b.end, b.width, g_failed[9].load(), e->old_photo.on, e->negative.amount, g_failed[10].load(), e->soft_glow.amount,
                e->soft_glow.contrast, g_failed[11].load(), e->haze.amount, e->haze.start, g_failed[12].load(), e->painting.cracks != 0);
        const auto& k = s.clouds;
        NXLOG_I(kTag, "clouds: failed %u, now %d, amount %.2f density %.2f, kinds %.2f %.2f %.2f %.2f, light %.0f %.0f %.0f from (%.2f %.2f %.2f), moving %.4f/s", g_no_clouds.load(),
                k.map != 0, k.amount, k.density, k.weights[0], k.weights[1], k.weights[2], k.weights[3], k.light_color[0], k.light_color[1], k.light_color[2],
                k.light_direction[0], k.light_direction[1], k.light_direction[2], k.speed);
    }
}

bool own_read_cube_light(Addr environment, Addr settings, own::LightCubes& out) {
    static thread_local own::Ramp spare;               // read_all has said why: it is made outside
    spare.reserve(1024);
    out.ramp.clear();
    out.ramp.reserve(256);
    GlowSource sources[2];
    bool read = false;
    if (!guarded([&] { read = read_cube_light(environment, settings, out, spare, sources); }) || !read) return false;
    for (int i = 0; i < 2; ++i)
        if (sources[i].texture && !(out.glow[i] = glow_of(sources[i]))) return false;
    return true;
}

void own_left_to_the_game(int64_t ago) {
    int64_t none = 0;
    g_left.compare_exchange_strong(none, now_ns() - ago, std::memory_order_relaxed);
}

void own_keep_pushes(Addr graph, const own::PlantPushes& p) {
    if (Start* s = start_of(graph)) s->pushes = p;
}
void own_graph_over(Addr graph) {
    if (Start* s = start_of(graph)) *s = {};
}

Given own_given(const ::Ctx& c) {
    Given g;
    g.frame = own::frame_number();
    Addr graph = 0;
    if (!guarded([&] { Reader r; graph = r.ptr(c.x[20] - kTaskGraph, 0); })) {
        g.cut_short = true;
        return g;
    }
    if (const Start* s = start_of(graph)) {
        g.frame = s->frame;
        g.cut_short = s->cut_short;
        if (g.cut_short) return g;
        g.effects = s->effects;
        g.pushes = s->pushes;
    } else if (g_hook || g_heard.load(std::memory_order_relaxed) == g_hooked.load(std::memory_order_relaxed)) {   // ours was switched on in the middle of this graph. Without the hook every scene has the defaults
        static std::atomic<uint32_t> left_out{0};
        if (const uint32_t n = ++left_out; n == 1 || n % 1000 == 0) NXLOG_W(kTag, "a scene is left out: nothing was seen of its graph's start (%u times)", n);
        g.cut_short = true;
        return g;
    }
    if (!own::part_enabled("effects")) {
        g.effects = nullptr;
    } else if (!g.effects) {
        ++g_unknown_view;
        static const auto plain = [] {
            auto e = std::make_shared<own::Effects>();
            e->sky.unread = true;                      // nobody knows whether there is one
            return std::shared_ptr<const own::Effects>(std::move(e));
        }();
        g.effects = plain;
    }
    return g;
}

bool own_effects_install(const Registrations& hooks) {
    if (g_hook) return true;
    ++g_hooked;
    const auto& t = own_addresses();
    g_hook = hooks.add_inline(kMain + t.kEnter, graph_start, nullptr);
    if (!g_hook) {
        NXLOG_W(kTag, "build %s: cannot register effects inline hook at main+%x", g_build.build_id, t.kEnter);
        return false;
    }
    g_push_hook = hooks.add_mid(kMain + t.kListReady, pushes::list_ready, nullptr);
    if (!g_push_hook) NXLOG_W(kTag, "build %s: cannot register plant midhook at main+%x", g_build.build_id, t.kListReady);
    if (g_push_hook && (!own::part_enabled("particles") || own_moves_install(hooks))) return true;
    own_effects_remove();
    return false;
}
void own_effects_remove() {
    own_left_to_the_game();
    own_moves_remove();
    if (g_hook) hook_remove(g_hook);
    if (g_push_hook) hook_remove(g_push_hook);
    g_hook = g_push_hook = 0;
    ++g_hooked;
}
uint32_t own_effects_hook() { return g_hook; }


}  // namespace nxrt::games::ObeliskChamber::own_read
