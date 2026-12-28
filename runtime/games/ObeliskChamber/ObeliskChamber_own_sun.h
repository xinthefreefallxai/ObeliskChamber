// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cmath>
#include <memory>
#include <set>

#include "ObeliskChamber_own_reader.h"
#include "ObeliskChamber_own_self_fit.h"
#include "nxrt/log.h"
#include "nxrt/own_color.h"

namespace nxrt::games::ObeliskChamber::own_read {

// Allocated only on the thread that reads lights, before entering the guarded read.
struct LampScratch {
    std::array<own::LocalLight, own::kMaxLocalLights> checked;
    std::set<uint32_t> unknown;
};
inline LampScratch& lamp_scratch() {
    thread_local auto storage = std::make_unique<LampScratch>();
    return *storage;
}

// In the primaries that the light is reckoned in, with a mean of 1.
inline std::array<float, 3> shade_tint(uint32_t mode, const std::array<float, 3>& rgb) {
    const auto& matrix = mode == 5 || mode == 6 ? own::kP3ToBt2020 :
                         mode == 3 || mode == 4 ? own::kBt709ToBt2020 : own::kNoChange;
    auto scene = own::turned(matrix, rgb);
    const float mean = (scene[0] + scene[1] + scene[2]) / 3;
    if (mean > 1e-7f) for (float& x : scene) x /= mean;
    return scene;
}

// The same for the two colours of the shade on people. They are always taken for BT.709, also where the picture is made for P3.
inline std::array<float, 3> figure_shade_tint(uint32_t mode, const std::array<float, 3>& rgb) { return shade_tint(mode == 5 || mode == 6 ? 3 : mode, rgb); }

// The two ends of the distance blend carry a scaled colour and a separate
// rate. Folding strength into the rate changes the colour between the ends.
inline void shade_endpoint(uint32_t mode, const std::array<float, 3>& rgb, float strength, float rate,
                           float* tint, float& gain) {
    const auto color = shade_tint(mode, rgb);
    for (unsigned i = 0; i < 3; ++i) tint[i] = color[i] * strength;
    gain = rate;
}

// Only the explicit clear pass proves the absence of sun shadows. The separate
// character pass is independently enabled, even underground with a black sun.
struct SunView {
    Addr owner = 0;
    uint32_t count = 0;
    bool absent = false;
    Addr people = 0, deferred = 0;
};

// The view can request immediate updates of all distant casters,
// for example in stormy weather. Settings use one-based map numbers.
inline bool read_rotation(Addr task, own::SunLayout& sun) {
    Reader r;
    const auto settings = r.ptr(r.ptr(r.ptr(task, 80), 0), 8);
    const auto base = r.ptr(settings, 24), scene = r.ptr(settings, 32);
    const bool local = r.get<uint8_t>(scene, 882) != 0;
    const auto rotate = r.get<uint8_t>(scene, local ? 881 : 912);
    const auto first = r.get<uint32_t>(base, r.get<uint8_t>(base, 168) ? 164 : 200);
    if (!r.ok || rotate > 1 || !first || first > 5) return false;
    sun.rotate_from = rotate ? std::max(2u, first - 1) : 5u;
    return true;
}

// Each shadow camera can have a test of the size on its map. It counts the
// points of the game's own map, whatever the size of ours is.
inline bool read_area_limits(Addr owner, own::SunLayout& sun) {
    Reader r;
    const auto scene = r.ptr(owner, 8), views = r.ptr(scene, 112), end = r.ptr(scene, 120);
    const auto count = r.get<uint32_t>(scene, 0);
    if (!r.ok || !count || count > 64 || end < views || (end - views) / 48 < count ||
        r.ptr(views, 0) != r.ptr(owner, 24) || !sun.count || sun.count > 5 || sun.count >= count) return false;
    float area[5]{};
    for (uint32_t i = 0; i < sun.count; ++i) {
        const auto camera = r.ptr(views, 48 * (i + 1));
        if (r.ptr(camera, 0) != kMain + own_addresses().kShadowCamera) return false;
        const auto begin = r.ptr(camera, 312), last = r.ptr(camera, 320);
        if (!r.ok || last < begin || (last - begin) % 24 || (last - begin) / 24 > 32) return false;
        for (Addr at = begin; at < last; at += 24) {
            if (r.ptr(at, 0) != kMain + own_addresses().kScreenAreaType) continue;
            const auto test = r.ptr(at, 16);
            if (r.ptr(test, 0) != kMain + own_addresses().kScreenArea) return false;
            if (!(r.get<uint8_t>(test, 8) & 1)) continue;   // switched off
            const auto values = r.get<std::array<int32_t, 3>>(test, 208);
            if (!r.ok || values[0] <= 0 || values[1] <= 0 || values[2] < 0) return false;
            area[i] = float(values[2]) / (float(values[0]) * float(values[1]));
        }
    }
    if (!r.ok) return false;
    for (uint32_t i = 0; i < sun.count; ++i) sun.area[i] = area[i];
    return true;
}

// The lighting setup writes the final, snapped orthographic fits here,
// including the place's far range and any leading cascades the view skips.
inline bool read_sun_layout(Addr task, Addr node, uint32_t count, own::SunLayout& out) {
    if (!node || count < 2 || count > 5) return false;
    Reader r;
    const Addr buffer = r.ptr(node, 208);
    if (!r.ok || r.ptr(buffer, 0) != kMain + own_addresses().kBufferHolder) return false;
    const Addr ring = r.ptr(buffer, 40);
    const auto side = r.get<uint32_t>(ring, 16);
    if (!r.ok || side > 1) return false;
    const auto range = r.get<std::array<Addr, 2>>(ring, 24 + 16 * side);
    if (!r.ok || range[1] != 0x1e0) return false;
    const auto rows = r.get<std::array<std::array<float, 4>, 30>>(range[0], 0);
    if (!r.ok) return false;
    own::SunLayout result;
    result.count = count;
    result.inverse_fade = rows[20][0];
    result.turn = rows[29][0];
    if (!std::isfinite(result.turn) || !(std::isfinite(result.inverse_fade) && result.inverse_fade >= 0)) return false;
    for (uint32_t i = 0; i < count; ++i) {
        const auto* m = &rows[4*i];
        // m is part of the outer array of rows. Only orthographic maps are supported.
        if (m[3] != std::array<float, 4>{0,0,0,1}) return false;
        for (unsigned j = 0; j < 3; ++j) {
            const float len = std::hypot(m[j][0], m[j][1], m[j][2]);
            if (!(len > 0 && std::isfinite(len) && std::isfinite(m[j][3]))) return false;
            for (unsigned a = 0; a < 4; ++a)
                result.clip[i][4*j+a] = j == 2 ? m[3][a] - m[j][a] : m[j][a];
        }
        if (i >= 4) continue;
        result.texel[i] = rows[21][i];
        if (!(result.texel[i] > 0 && result.texel[i] <= 1)) return false;
        result.bias[i] = -rows[22][i];
        result.normal[i] = rows[23][i];
        if (!std::isfinite(result.bias[i]) || !std::isfinite(result.normal[i])) return false;
        if (i + 1 == count) continue;
        const auto& ball = rows[24+i];
        if (!(ball[3] > 0)) return false;
        for (unsigned a = 0; a < 4; ++a) {
            if (!std::isfinite(ball[a])) return false;
            result.sphere[i][a] = ball[a];
        }
    }
    if (count > 2) {
        const Addr settings = r.ptr(r.ptr(r.ptr(task, 80), 0), 8);
        const Addr group = r.ptr(settings, 24);
        for (uint32_t i = 0; i < 2; ++i) {
            const auto flag = 608 + 80*i + 40;
            const auto local = r.get<uint8_t>(group, flag);
            const float bias = r.get<float>(group, local ? flag - 4 : flag + 32);
            if (!r.ok || !std::isfinite(bias)) return false;
            result.character_bias[i] = bias;
        }
    }
    out = result;
    return true;
}

// The native caster projection already includes the reflected seen sun or
// moon and the view's blend with forward. Preserve its orientation.
inline bool personal_map(Addr at, own::SelfShadow& map) {
    Reader r;
    map.size = r.get<uint32_t>(at, 144);
    map.fade = r.get<float>(at, 152);
    if (map.size < 4 || map.size > 16384 || r.get<uint32_t>(at, 148) != map.size || !(map.fade >= 0 && map.fade <= 1)) return false;
    const Addr ring = at + 64;
    const auto side = r.get<uint32_t>(ring, 16);
    if (side > 1) return false;
    const auto range = r.get<std::array<Addr, 2>>(ring, 24 + 16 * side);
    if (!r.ok || range[1] != 0xfc || !r.span(range[0], range[1])) return false;
    const auto clip = r.get<std::array<float, 16>>(range[0], 112);
    if (!r.ok || clip[12] != 0 || clip[13] != 0 || clip[14] != 0 || clip[15] != 1) return false;
    for (float x : clip) if (!std::isfinite(x)) return false;
    for (unsigned j = 0; j < 12; j += 4) {
        const float d = std::hypot(clip[j], clip[j + 1], clip[j + 2]);
        if (!(d > 0 && std::isfinite(d))) return false;
        if (j == 8) {
            map.depth = 1 / d;
            if (!std::isfinite(map.depth)) return false;
        }
    }
    // The game clears this shadow to one. Our maps clear to zero.
    for (unsigned j = 0; j < 12; ++j) map.clip[j] = j < 8 ? clip[j] : clip[j + 4] - clip[j];
    return true;
}

// The second ring is used by the caster and the first by the receiver. Read
// only enabled, visible rows and use the same projection as the caster.
inline bool read_self_shadows(Addr people, own::Scene& scene) {
    scene.self_shadows = 0;
    std::fill_n(scene.personal, 16, own::SelfShadow{});
    Reader r;
    const Addr begin = r.ptr(people, 8), end = r.ptr(people, 16);
    constexpr unsigned stride = 160;
    if (!r.ok || end < begin || (end - begin) % stride || end - begin > 16 * stride) return false;
    if (begin == end) return true;
    if (!r.span(begin, end - begin)) return false;
    std::array<own::SelfShadow, 16> fitted{};
    std::array<Addr, 16> actor{};
    uint32_t count = 0;
    bool complete = true;
    for (Addr at = begin; at < end; at += stride) {
        if (r.get<uint8_t>(at, 0) != 1 || (r.get<uint8_t>(at, 1) & 1) || r.get<uint8_t>(at, 128) != 1) continue;
        const auto slot = r.get<uint32_t>(at, 4);
        if (!r.ok) return false;
        if (slot >= fitted.size() || fitted[slot].size) {
            complete = false;
            continue;
        }
        actor[slot] = r.ptr(at, 120);
        auto& map = fitted[slot];
        map.actor = actor[slot];
        if (!personal_map(at, map)) {
            map = {};
            actor[slot] = 0;
            complete = false;
            continue;
        }
        ++count;
    }
    if (!r.ok) return false;
    // Traverse the pose list once, preserving the supplied slot numbers.
    // An absent pose or camera leaves the validated game projection intact.
    self_fit::View view{};
    if (count && self_fit::camera(scene, view)) {
        Reader poses;
        uint32_t left = count;
        Addr node = poses.ptr(people, 48);
        for (unsigned steps = 0; poses.ok && node && left && steps < 1024; ++steps) {
            const Addr id = poses.ptr(node, 16);
            if (!poses.ok || !id) break;
            for (size_t i = 0; i < actor.size(); ++i) {
                if (id != actor[i]) continue;
                const auto lo = poses.get<std::array<float, 3>>(node, 64);
                const auto hi = poses.get<std::array<float, 3>>(node, 80);
                if (!poses.ok) break;
                if (self_fit::fit(view, lo, hi, fitted[i]) == self_fit::Result::Empty) {
                    fitted[i] = {};
                    --count;
                }
                actor[i] = 0;
                --left;
            }
            node = poses.ptr(node, 0);
        }
        if (left) {
            static std::atomic_flag warned{};
            if (!warned.test_and_set()) NXLOG_W("own", "missing posed bounds, keeping the game's character projection");
        }
    }
    scene.self_shadows = count;
    std::copy(fitted.begin(), fitted.end(), scene.personal);
    return complete;
}

// CharaShadowPass checks this view's own value, falling back to its inherited setting.
inline bool read_people_cast(Addr task, bool& enabled) {
    Reader r;
    const Addr settings = r.ptr(r.ptr(r.ptr(task, 80), 0), 8);
    const Addr scene = r.ptr(settings, 224);
    const auto active = r.get<uint8_t>(scene, 1682);
    const auto value = r.get<uint8_t>(scene, active ? 1681 : 1712);
    if (!r.ok || value > 1) return false;
    enabled = value != 0;
    return true;
}

// The depth setup closure captures only its first argument. Its spare words may contain stale
// pointers from another pass. Find the executing sun closure in this graph and match its camera.
inline SunView sun_view(Addr task, Addr inputs, Addr camera) {
    Reader r;
    if (task < 32 || inputs < 88 || !camera || r.ptr(inputs - 88, 0) != kMain + own_addresses().kDepthTable) return {};
    const Addr graph = r.ptr(task - 32, 0);
    const Addr first = r.ptr(graph, 48), end = r.ptr(graph, 56);
    if (!r.ok || end <= first || (end - first) % 8 || end - first > 192 * 8 || !r.span(first, end - first)) return {};
    bool incomplete = false, clear = false, main_pass = false;
    SunView view;
    for (Addr at = first; at < end; at += 8) {
        Reader item;
        const Addr node = item.ptr(at, 0);
        const Addr type = item.ptr(node, 0);
        if (!item.ok || !type) { incomplete = true; continue; }
        if (type != kMain + own_addresses().kShadowNode && type != kMain + own_addresses().kShadowClearNode && type != kMain + own_addresses().kSelfShadowNode && type != kMain + own_addresses().kDeferredNode) continue;
        if (!(item.get<uint8_t>(node, 84) & 1)) {
            incomplete |= !item.ok;
            continue;
        }
        if (type == kMain + own_addresses().kDeferredNode) {
            if (item.ptr(node, 352) == node + 320 && item.ptr(node, 320) == kMain + own_addresses().kDeferredClosure &&
                item.ptr(item.ptr(node, 328), 40) == camera && item.ptr(node, 200) == item.ptr(inputs, 8) && item.ok)
                view.deferred = node;
            continue;
        }
        if (type == kMain + own_addresses().kShadowClearNode) {
            if (item.ptr(node, 224) == node + 192 && item.ptr(node, 192) == kMain + own_addresses().kShadowClearClosure && item.ok) clear = true;
            else incomplete = true;
            continue;
        }
        if (type == kMain + own_addresses().kSelfShadowNode) {
            if (item.ptr(node, 368) != node + 336 || item.ptr(node, 336) != kMain + own_addresses().kSelfShadowClosure) { incomplete = true; continue; }
            const auto other = item.ptr(item.ptr(node, 344), 40);
            if (other == camera) {
                view.people = item.ptr(node, 352);
                incomplete |= !view.people;
            }
            incomplete |= !item.ok || !other;
            continue;
        }
        main_pass = true;
        const Addr closure = item.ptr(node, 304);
        if (closure != node + 272 || item.ptr(closure, 0) != kMain + own_addresses().kShadowClosure) {
            incomplete = true;
            continue;
        }
        const Addr owner = item.ptr(closure, 8);
        const Addr other = item.ptr(owner, 40);
        if (other != camera) {
            incomplete |= !item.ok || !other;
            continue;
        }
        // The task iterates the count in its own inputs. The owner can have space for more.
        const auto count = item.get<uint32_t>(node, 168);
        if (item.ok && count && count <= 5 && !view.owner) {
            // The character pass can follow the sun in the same graph.
            view.owner = owner;
            view.count = count;
        }
        incomplete |= !item.ok || count > 5;
    }
    view.absent = clear && !main_pass && !incomplete;
    return view;
}

}  // namespace nxrt::games::ObeliskChamber::own_read
