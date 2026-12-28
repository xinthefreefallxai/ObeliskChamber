// SPDX-License-Identifier: GPL-3.0-or-later
// [gfx] own_renderer: which lamps throw shadows of people in a view, and who stands near each (own::LampShadow). The game picks them, nearest first,
// and keeps a list of simple shapes for each. Nothing is picked anew here.
#pragma once
#include "ObeliskChamber_own_reader.h"

namespace nxrt::games::ObeliskChamber::own_read {

struct LampLists {
    struct Entry {
        own::LampShadow lamp;
        Addr list = 0;
        uint32_t layer = 0;               // of the shapes that are meant for this kind of lamp
    };
    std::array<Entry, own::kMaxLampShadows> lamps;
    uint32_t count = 0;
    uint32_t odd = 0;                     // those left out because their numbers cannot be right
    bool soft = false;
    uint32_t quality = 0;
    float radius = 3;                     // in texels
};

// A setting of a view: its own value where it has one, else the default.
template<class T> T lamp_setting(Reader& r, Addr group, uint32_t own, uint32_t value, uint32_t standard) {
    return r.get<T>(group, r.get<uint8_t>(group, own) ? value : standard);
}

// The chosen lamps of the view with this camera. False: they are not as we know them, and out has none. None without the pass, as from above and
// on the world map. One lamp that is odd or has faded costs only itself.
inline bool read_lamp_lists(Addr task, Addr camera, LampLists& out) {
    out.count = out.odd = 0;
    Reader r;
    if (task < kTaskGraph || !camera) return false;
    const Addr graph = r.ptr(task - kTaskGraph, 0), first = r.ptr(graph, 48), end = r.ptr(graph, 56);
    if (!r.ok || end <= first || (end - first) % 8 || end - first > 192 * 8 || !r.span(first, end - first)) return false;
    Addr pass = 0;
    bool unknown = false;
    for (Addr at = first; at < end && !pass; at += 8) {
        Reader item;
        const Addr node = item.ptr(at, 0);
        if (item.ptr(node, 0) != kMain + own_addresses().kLocalShadowNode) continue;
        if (!item.ok) { unknown = true; continue; }
        if (!(item.get<uint8_t>(node, 84) & 1)) continue;
        const Addr closure = item.ptr(node, 176), held = item.ptr(closure, 8);
        if (closure != node + 144 || item.ptr(closure, 0) != kMain + own_addresses().kLocalShadowClosure || !item.ok) { unknown = true; continue; }
        if (item.ptr(held, 0x28) == camera && item.ok) pass = held;      // another view's has another camera
    }
    if (!pass) return !unknown;
    const Addr buffers = r.ptr(pass, 0x68);
    const uint32_t chosen[2] = {r.get<uint32_t>(buffers, 180), r.get<uint32_t>(buffers, 232)};
    // The game allows as many for both kinds together.
    if (!r.ok || chosen[0] > own::kMaxLampShadows || chosen[1] > own::kMaxLampShadows - chosen[0]) return false;
    uint32_t count = 0, odd = 0;
    std::array<LampLists::Entry, own::kMaxLampShadows> found;
    for (uint32_t spot = 0; spot < 2; ++spot) {
        const Addr rows = r.ptr(buffers, spot ? 264 : 208), lists = r.ptr(pass, spot ? 0x58 : 0x48);
        const auto layer = r.get<uint32_t>(pass, spot ? 0x90 : 0x94);
        for (uint32_t i = 0; i < chosen[spot]; ++i) {
            // The place in the row itself is that of a ball around the light, which for a spot is somewhere in its cone.
            Reader one;
            const Addr lamp = one.ptr(one.ptr(rows, 8 * uint64_t{i}), 8);
            const auto place = one.get<std::array<float, 3>>(lamp, 16);
            const auto reach = one.get<float>(lamp, 32);
            const Addr list = one.ptr(lists, 16 * uint64_t{i});
            // The game picks a lamp whatever its reach is. Faded to nothing it lights nobody, and some scenes let one reach 100 km.
            if (one.ok && reach <= 0.01f) continue;
            if (!one.ok || !list || !(reach <= 1e8f) || !std::ranges::all_of(place, [](float v) { return std::abs(v) < 1e7f; })) {
                ++odd;
                continue;
            }
            auto& entry = found[count++];
            entry.lamp.reach = reach;
            entry.lamp.spot = spot != 0;
            std::copy_n(place.data(), 3, entry.lamp.position);
            entry.list = list;
            entry.layer = layer;
        }
    }
    if (!r.ok) return false;
    out.lamps = found;
    out.count = count;
    out.odd = odd;
    Reader look;
    const Addr group = look.ptr(look.ptr(look.ptr(look.ptr(task, 80), 0), 8), 32);
    const auto soft = lamp_setting<uint8_t>(look, group, 954, 953, 984);
    const auto quality = lamp_setting<uint32_t>(look, group, 1032, 1028, 1064);
    const auto radius = lamp_setting<float>(look, group, 1112, 1108, 1144);
    if (look.ok && soft <= 1 && radius >= 0 && radius <= 64) {
        out.soft = soft != 0;
        out.quality = quality;
        out.radius = radius;
    }
    return true;
}

}  // namespace nxrt::games::ObeliskChamber::own_read
