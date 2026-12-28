// SPDX-License-Identifier: GPL-3.0-or-later
// Per-view settings for the light lost in corners, short shadows and water reflections, read at the depth pass.
#pragma once
#include <algorithm>
#include <atomic>
#include <cmath>
#include <string>

#include "ObeliskChamber_game.h"
#include "ObeliskChamber_own_reader.h"
#include "nxrt/log.h"
#include "nxrt/own_surfaces.h"
#include "nxrt/own_projection.h"

namespace nxrt::games::ObeliskChamber::own_read {
namespace surfaces {

struct Settings {
    Reader r;
    Addr object = 0;
    bool enabled(unsigned flag) {
        return (r.get<uint8_t>(object, r.get<uint8_t>(object, flag) ? flag - 1 : flag + 30) & 1) != 0;
    }
    template<class T> T number(unsigned flag) {
        return r.get<T>(object, r.get<uint8_t>(object, flag) ? flag - 4 : flag + 32);
    }
    float value(unsigned flag, float limit) {
        const float v = number<float>(flag);
        r.ok = r.ok && v >= 0 && v <= limit;
        return v;
    }
};

enum class Failure { None, View, Corners, Contact };

// A transient read failure can use this camera's last values once. Each depth reader owns its
// small cache. Never carry a setting between views, across a cut or after losing the owner.
struct Previous {
    Addr camera = 0, groups = 0;
    uint32_t shot = 0;
    own::SurfaceSettings settings;
};

// The argument belongs to this graph. The buffers uploaded by later passes can still hold a previous view.
inline Failure read(Addr task, Addr inputs, own::SurfaceSettings& out, Addr& kind, Previous& key, bool corners = true) {
    out = {};
    Settings s;
    Reader& r = s.r;
    if (r.ptr(task, 56) != inputs || r.ptr(task, 64) != inputs + 24) return Failure::View;
    const Addr groups = r.ptr(r.ptr(r.ptr(task, 80), 0), 8);
    if (!r.ok || !groups) return Failure::View;
    key.groups = groups;
    key.camera = r.ptr(r.ptr(inputs, 0), 40);
    if (!r.ok || !key.camera) return Failure::View;
    s.object = r.ptr(groups, 56);
    kind = r.ptr(s.object, 0);
    if (kind != kMain + own_addresses().kAO) return Failure::Corners;

    // Direct light and tint also apply to other sources of occlusion when the screen contributes nothing.
    own::SurfaceSettings::Corners ao;
    ao.direct = s.value(96, 1);
    ao.tint = s.value(176, 1);
    // The pass runs only when enabled with positive strength.
    if (corners && s.enabled(250)) ao.strength = s.value(568, 1);
    if (!r.ok) return Failure::Corners;
    if (ao.strength > 0) {
        // Conservative corruption guards (guesses, not tuning). Authored radii span 0.26 to 1 and powers 1 to 3.75.
        ao.radius = s.value(328, 1000);
        ao.bias = s.value(408, 1);
        ao.power = s.value(488, 128);
        if (!r.ok || ao.radius <= 0 || ao.bias >= 1 || ao.power <= 0) return Failure::Corners;
    }
    out.corners = ao;

    s.object = r.ptr(groups, 40);
    kind = r.ptr(s.object, 0);
    if (kind != kMain + own_addresses().kContact) return Failure::Contact;
    if (!s.enabled(90)) return r.ok ? Failure::None : Failure::Contact;
    own::SurfaceSettings::Contact cs;
    cs.opacity = s.value(488, 1);
    cs.length = s.value(168, 1000);
    cs.steps = s.number<uint32_t>(248);
    cs.thickness = s.value(328, 100) / 100.0f;
    cs.bias = s.value(408, 1);
    cs.near_distance = s.value(568, 1e6f);
    cs.far_distance = s.value(648, 1e6f);
    cs.power = s.value(728, 128);
    cs.exclude_grass = s.enabled(802);
    cs.min_angle = s.value(880, 180);
    // Bound shader work even on a corrupt count. 128 is a safety limit, eight times the default.
    if (!r.ok || cs.steps > 128 || cs.power <= 0) return Failure::Contact;
    if (cs.steps && cs.length > 0 && cs.far_distance > 0) out.contact = cs;
    return Failure::None;
}

// The current field belongs to the scene shared by the depth and deferred-light passes.
// Its texture stores two heights. The height overrides and receiver cutoffs are independent per layer.
inline bool baked(Addr task, Addr inputs, own::SurfaceSettings::Baked& out) {
    out = {};
    Settings s;
    Reader& r = s.r;
    const Addr arg = r.ptr(task, 80);
    const Addr scene = r.ptr(r.ptr(inputs, 96), 8);
    const Addr field = r.ptr(scene, 248);
    if (!field) return r.ok;   // includes the world map and any layer with no overhead picture
    s.object = r.ptr(r.ptr(r.ptr(arg, 0), 8), 72);
    if (r.ptr(s.object, 0) != kMain + own_addresses().kWorldAO) return false;
    own::SurfaceSettings::Baked b;
    b.shift = s.number<float>(96);
    b.power = s.number<float>(256);
    b.minimum = s.value(336, 1);
    b.scale = r.get<float>(field, 32);
    b.origin = r.get<float>(field, 36);
    if (!std::isfinite(b.shift) || !(b.power > 0 && std::isfinite(b.power)) ||
        !(b.scale > 0 && std::isfinite(b.scale)) || !std::isfinite(b.origin)) return false;
    for (unsigned i = 0; i < 4; ++i) {
        b.uv[i] = r.get<float>(field, 16 + i * 4);
        if (!std::isfinite(b.uv[i])) return false;
    }
    for (unsigned i = 0; i < 2; ++i) {
        const unsigned at = 64 + i * 12;
        if (r.get<uint8_t>(field, at) == 1) {
            const float span = b.scale * r.get<float>(field, at + 4);
            if (!(span > 0)) return false;
            b.rate[i] = 1 / span;
        } else b.rate[i] = r.get<float>(field, 48 + i * 4);
        if (r.get<uint8_t>(field, at + 1) == 1) b.threshold[i] = b.origin + b.scale * r.get<float>(field, at + 8);
        if (!(b.rate[i] >= 0 && std::isfinite(b.rate[i])) || !std::isfinite(b.threshold[i])) return false;
    }
    const Addr texture = r.ptr(field, 0);
    const auto id = r.get<uint32_t>(field, 8);
    const auto header = r.get<nvn::be::GuestHeader>(texture, 0);
    if (!r.ok || !id || id >= (1u << 20) || header.magic != nvn::be::kGuestMagic ||
        header.kind != static_cast<uint32_t>(nvn::be::Texture::kKind) || !header.host) return false;
    b.texture = (uint64_t{own::texture_tag(reinterpret_cast<uint64_t>(header.host))} << 32) | id;
    if (own_texture_seen) own_texture_seen(b.texture, texture);
    out = b;
    return true;
}

// A moving camera or an adjacent area can change the list and the world transforms.
enum class SpotResult { Ready, Waiting, Unknown };

inline SpotResult spot(Reader& r, Addr callback, own::DarkSpot& out) {
    if (r.ptr(callback, 0) != kMain + own_addresses().kDecalCallback) return SpotResult::Unknown;
    const Addr box = r.ptr(callback, 8);
    if (!r.span(box, 428)) return SpotResult::Unknown;
    const auto copy = [box](auto& value, unsigned offset) {
        std::memcpy(&value, reinterpret_cast<const void*>(box + offset), sizeof(value));
    };
    Addr table, image;
    uint8_t ready;
    uint32_t mode, id, sampler;
    copy(table, 0);
    if (table != kMain + own_addresses().kDecalObject) return SpotResult::Unknown;
    copy(ready, 264);
    if (ready != 1) return SpotResult::Waiting;
    copy(mode, 424);
    if (mode > 1) return SpotResult::Unknown;
    copy(image, 248);
    copy(id, 256);
    copy(sampler, 408);
    const auto h = r.get<nvn::be::GuestHeader>(image, 0);
    if (!r.ok || !id || id >= (1u << 20) || !sampler || sampler > 0xfff || !h.host ||
        h.magic != nvn::be::kGuestMagic || h.kind != static_cast<uint32_t>(nvn::be::Texture::kKind)) return SpotResult::Unknown;
    float axes[4][4];
    copy(axes, 176);
    copy(out.uv, 272);
    copy(out.strength, 416);
    if (!(out.strength >= 0 && out.strength <= 1)) return SpotResult::Unknown;
    for (float v : out.uv) if (!std::isfinite(v)) return SpotResult::Unknown;
    for (unsigned i = 0; i < 3; ++i)
        for (unsigned j = 0; j < 4; ++j) out.to_world[4 * i + j] = axes[j][i];
    if (!own::box_coordinates(axes[3], axes[0], axes[1], axes[2], out.to_box, out.mirrored)) return SpotResult::Unknown;
    out.picture = nvn::be::make_texture_handle(id, sampler) | uint64_t{own::texture_tag(reinterpret_cast<uint64_t>(h.host))} << 32;
    if (own_texture_seen) own_texture_seen(out.picture, image);
    return SpotResult::Ready;
}

// The view's reflection settings, before its water pass has uploaded them. The full-screen
// program is never dispatched. A disabled view, or one without water, needs no reflection target.
inline uint32_t water_limit(std::string setting) {
    for (char& c : setting) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    if (setting == "off" || setting == "0") return 0;
    if (setting == "reduced" || setting == "low") return 8;
    return 128;   // same safety limit as the reader
}
// Why the settings were not taken: their type, and the number that is out of its limits if there is one.
struct Refused {
    Addr type = 0, camera = 0, groups = 0;
    const char* what = "an address";
    double value = 0;
};
inline bool water(Addr task, Addr inputs, own::WaterReflection& reflection, uint32_t limit = 128, Refused* why = nullptr) {
    Refused unused;
    Refused& no = why ? *why : unused;
    no = {};
    reflection = {};
    if (!limit || !g_build.own || !own_addresses().draws_water_reflections()) return true;
    Settings s;
    Reader& r = s.r;
    if (!inputs || r.ptr(task, 56) != inputs || r.ptr(task, 64) != inputs + 24) return false;
    no.camera = r.ptr(r.ptr(inputs, 0), 40);
    if (!r.ok || !no.camera) return false;
    no.groups = r.ptr(r.ptr(r.ptr(task, 80), 0), 8);
    s.object = r.ptr(no.groups, 48);
    no.type = r.ptr(s.object, 0);
    if (no.type != kMain + own_addresses().kWaterReflection) { no.what = "the type"; return false; }
    if (!s.enabled(90)) return r.ok;
    own::WaterReflection w;
    bool taken = true;
    const auto check = [&](const char* what, double v, bool ok) {
        if (ok || !taken || !r.ok) return;
        taken = false;
        no.what = what;
        no.value = v;
    };
    // The most of each number is a guess to reject a damaged group. The place files have 16 or 32 steps and 8 refinements.
    const auto real = [&](const char* what, unsigned flag, float most, bool some = false) {
        const float v = s.number<float>(flag);
        check(what, v, v >= 0 && v <= most && (v > 0 || !some));   // NaN is refused too
        return v;
    };
    const auto whole = [&](const char* what, unsigned flag, uint32_t most) {
        const auto v = s.number<uint32_t>(flag);
        check(what, v, v <= most);
        return v;
    };
    w.resolution = whole("resolution", 168, 3);
    w.length = real("length", 328, 10000, true);
    w.trace = whole("steps", 408, 128);
    w.bias = real("bias", 488, 1);
    w.normal = real("normal weight", 568, 1);
    w.power = real("distance power", 648, 128, true);
    w.jitter = s.enabled(722);
    w.refine = whole("refinements", 800, 32);
    w.fill = s.enabled(874);
    w.unseen = s.enabled(1018);
    w.advanced = s.enabled(1090);
    w.intensity = real("intensity", 1168, 1000);
    w.history = real("kept share", 1248, 1);
    w.speed = real("rejection speed", 1328, 1, true);
    if (!r.ok || !taken) return false;
    w.trace = std::min(w.trace, limit);
    reflection = w;
    return true;
}


// Keep one good read through a single bad frame, only for this camera, group and shot (own_shot: a cut may be seen by a frame that never comes here, or on another thread).
inline void read_water(Addr task, Addr inputs, own::WaterReflection& reflection, uint32_t limit, uint32_t shot) {
    Refused why;
    const bool read = water(task, inputs, reflection, limit, &why);
    static thread_local std::array<Previous, 4> recent{};
    if (!why.camera) recent = {};
    for (auto& old : recent) {
        if (!old.camera || old.camera != why.camera) continue;
        if (!read && old.groups == why.groups && old.shot == shot && why.type == kMain + own_addresses().kWaterReflection)
            reflection = old.settings.reflection;
        old = {};
    }
    std::move_backward(recent.begin(), recent.end() - 1, recent.end());
    recent.front() = {};
    if (read) {
        recent.front().camera = why.camera;
        recent.front().groups = why.groups;
        recent.front().shot = shot;
        recent.front().settings.reflection = reflection;
        return;
    }
    static std::atomic<uint32_t> lost{};
    if (const auto n = ++lost; n == 1 || n % 300 == 0)
        NXLOG_W("own", "cannot read water settings in %u views: %s refused (%g), %s", n, why.what, why.value,
                reflection.enabled() ? "keeping the previous settings once" : "using only cubes");
}

inline bool water_layer(uint64_t name, const own::WaterReflection& settings) {
    return name == 0x97f9c519fa5b6203 && settings.enabled();   // SSR
}
inline std::vector<own::Draw>* clear_layer(uint64_t name, own::Scene& scene) {
    if (name == 0x9fc3568ec8629bda || name == 0x7a19439ab1278b3c) return &scene.clear_draws;   // water and fog
    return water_layer(name, scene.surfaces.reflection) ? &scene.water_draws : nullptr;
}

inline void keep_water(own::Scene& scene, const own::WaterReflection& settings) {
    scene.surfaces.reflection = scene.water_draws.empty() ? own::WaterReflection{} : settings;
}
}  // namespace surfaces

inline void own_read_surfaces(Addr task, Addr inputs, own::SurfaceSettings& out, uint32_t shot) {
    using surfaces::Failure;
    Addr kind = 0;
    Failure why = Failure::View;
    surfaces::Previous key;
    if (!guarded([&] { why = surfaces::read(task, inputs, out, kind, key, detail_corners); })) out = {};
    bool baked_ok = false;
    if (why != Failure::View) {
        if (!guarded([&] { baked_ok = surfaces::baked(task, inputs, out.baked); }) || !baked_ok) {
            baked_ok = false;
            out.baked = {};
            static std::atomic<uint32_t> lost{};
            if (const auto n = ++lost; n == 1 || n % 300 == 0) NXLOG_W("own", "cannot read overhead heights in %u views", n);
        }
    }
    static thread_local std::array<surfaces::Previous, 4> recent{};
    // Cache only actual reads. Reusing a previous value must not extend its lifetime.
    key.settings = out;
    key.shot = shot;
    if (!key.camera) recent = {};
    for (auto& old : recent) {
        if (!old.camera || old.camera != key.camera) continue;
        if (old.groups == key.groups && old.shot == shot) {
            if (why != Failure::None) {
                if (why != Failure::Contact) out.corners = old.settings.corners;
                out.contact = old.settings.contact;
            }
            if (!baked_ok && why != Failure::View) out.baked = old.settings.baked;
        }
        old = {};
    }
    std::move_backward(recent.begin(), recent.end() - 1, recent.end());
    recent.front() = why == Failure::None ? key : surfaces::Previous{};
    static std::atomic<uint32_t> total{}, views{}, corners{}, contacts{};
    static std::atomic<Addr> last_kind{};
    if (why != Failure::None) {
        last_kind = kind;
        if (why == Failure::View) ++views;
        if (why == Failure::Corners) ++corners;
        if (why == Failure::Contact) ++contacts;
    }
    if (const uint32_t n = ++total; n == 1 || n % 300 == 0) {
        const auto& a = out.corners;
        NXLOG_I("own", "surfaces %u: radius %.3f bias %.3f power %.3f strength %.3f direct %.3f tint %.3f, contact %u steps %.3f, "
                       "invalid view/corners/contact %u/%u/%u last type %llx",
                n, a.radius, a.bias, a.power, a.strength, a.direct, a.tint, out.contact.steps, out.contact.opacity,
                views.load(), corners.load(), contacts.load(), static_cast<unsigned long long>(last_kind.load()));
    }
}
}  // namespace nxrt::games::ObeliskChamber::own_read
