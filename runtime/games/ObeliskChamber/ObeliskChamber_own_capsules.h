// SPDX-License-Identifier: GPL-3.0-or-later
// The game's capsule task and its input list, at the depth hook.
#pragma once
#include "ObeliskChamber_own_reader.h"
#include "nxrt/log.h"

#include <algorithm>
#include <atomic>
#include <cmath>

namespace nxrt::games::ObeliskChamber::own_read {
namespace capsule {

struct Box {
    float axes[3][4], origin[4], low[4], high[4];
    float strength, unused, range;
};
static_assert(sizeof(Box) == 108);

// The shortest side becomes the diameter. Longer sides retain a segment or
// rectangle at the centre. Measure the distance in the object's local units,
// including when a skeleton scales or mirrors an axis.
inline bool convert(const Box& b, own::Capsule& c) {
    const auto finite = [](float x) { return std::isfinite(x); };
    float extent[3];
    for (int i = 0; i < 3; ++i) extent[i] = (b.high[i] - b.low[i]) * 0.5f;
    c.radius = std::min({extent[0], extent[1], extent[2]});
    c.strength = b.strength;
    c.falloff = c.radius * b.range;
    if (!(c.radius > 0 && c.strength >= 0 && c.falloff >= 0) || !finite(c.strength) || !finite(c.falloff)) return false;
    float det = 0;
    for (int i = 0; i < 3; ++i) {
        c.core[i] = extent[i] - c.radius;
        const float* a = b.axes[(i + 1) % 3];
        const float* d = b.axes[(i + 2) % 3];
        for (int j = 0; j < 3; ++j) {
            const int u = (j + 1) % 3, v = (j + 2) % 3;
            c.local[i][j] = a[u] * d[v] - a[v] * d[u];
            if (!i) det += b.axes[0][j] * c.local[0][j];
        }
    }
    if (det == 0 || !finite(det)) return false;
    for (int i = 0; i < 3; ++i) {
        c.center[i] = b.origin[i];
        c.local[i][3] = c.reach[i] = 0;
        for (int j = 0; j < 3; ++j) {
            c.local[i][j] /= det;
            c.local[i][3] -= c.local[i][j] * b.origin[j];
            c.center[i] += b.axes[j][i] * (b.low[j] + extent[j]);
            // Bound the rounded box about local zero, also for an off-centre source box.
            c.reach[i] += std::abs(b.axes[j][i]) * (extent[j] + c.falloff + std::abs(b.low[j] + extent[j]));
        }
        if (!finite(c.center[i]) || !finite(c.reach[i]) || !finite(c.local[i][3])) return false;
    }
    return true;
}

struct Counts {
    uint32_t lists = 0, invalid = 0;
    uint64_t overflow = 0;
    Addr unknown = 0;
};

inline bool read_node(Addr node, Addr scene, std::vector<own::Capsule>& out, Counts& counts) {
    Reader r;
    if (!(r.get<uint8_t>(node, 84) & 1) || r.ptr(node, 112) != scene) return r.ok;
    const Addr closure = r.ptr(node, 240);
    const Addr type = r.ptr(closure, 0);
    if (!r.ok || closure != node + 208 || type != kMain + own_addresses().kCapsuleClosure) {
        counts.unknown = type;
        return false;
    }
    const Addr owner = r.ptr(closure, 8);
    const Addr list = r.ptr(owner, 120);
    const auto [first, end, capacity] = r.get<std::array<Addr, 3>>(list, 0);
    if (!r.ok || end < first || capacity < end || (end - first) % 80) return false;
    ++counts.lists;
    const Addr count = (end - first) / 80;
    const Addr used = std::min<Addr>(count, own::kMaxCapsules - out.size());
    counts.overflow += count - used;
    if (!used) return true;
    if (!r.span(first, used * 80)) return false;
    out.reserve(out.size() + used);
    for (Addr i = 0; i < used; ++i) {
        Reader item;
        const auto box = item.get<Box>(item.ptr(first, i * 80), 16);
        own::Capsule c;
        if (item.ok && convert(box, c)) out.push_back(c);
        else ++counts.invalid;
    }
    return true;
}

inline void read(Addr task, Addr inputs, own::Scene& world) {
    Reader r;
    if (task < 32 || inputs < 88 || r.ptr(inputs - 88, 0) != kMain + own_addresses().kDepthTable) r.ok = false;
    const Addr graph = task >= 32 ? r.ptr(task - 32, 0) : 0;
    const Addr scene = r.ptr(inputs, 0);
    const Addr first = r.ptr(graph, 48), end = r.ptr(graph, 56);
    Counts counts;
    if (r.ok && scene && end > first && end - first <= 192 * 8 && !((end - first) % 8) && r.span(first, end - first)) {
        for (Addr at = first; at < end; at += 8) {
            Reader item;
            const Addr node = item.ptr(at, 0);
            const Addr table = item.ptr(node, 0);
            if (!item.ok || (table == kMain + own_addresses().kCapsuleNode && !read_node(node, scene, world.capsules, counts))) ++counts.invalid;
        }
    } else ++counts.invalid;

    static std::atomic<uint32_t> reads{}, failures{};
    const bool bad = counts.invalid || counts.overflow;
    if ((bad ? failures : reads).fetch_add(1, std::memory_order_relaxed) % 300 == 0)
        NXLOG_I("own", "capsules: %u lists, %zu records, %u invalid, %llu over limit, unknown closure 0x%llx",
                counts.lists, world.capsules.size(), counts.invalid, static_cast<unsigned long long>(counts.overflow),
                static_cast<unsigned long long>(counts.unknown));
}

}  // namespace capsule
}  // namespace nxrt::games::ObeliskChamber::own_read
