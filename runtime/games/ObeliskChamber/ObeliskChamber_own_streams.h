// SPDX-License-Identifier: GPL-3.0-or-later
// What takes a look at every vertex of a mesh, kept for as long as the mesh is used: the box of its vertices. The levels of detail of a mesh and all who
// wear it share their streams.
#pragma once

#include <volk.h>

#include <algorithm>
#include <cmath>
#include <map>
#include <optional>

#include "ObeliskChamber_own_reader.h"

namespace nxrt::games::ObeliskChamber::own_read {

// Key: the addresses of the streams and how they are laid out.
inline constexpr uint64_t kReadingsKept = 60;          // without a use
template <class Key, class T> class Kept {
public:
    // Before each reading. Another mesh can get the memory of one that is gone. anew: own::SceneMarks.
    void begin(bool anew) {
        ++now_;
        if (anew) known_.clear();
        else std::erase_if(known_, [&](const auto& k) { return now_ - k.second.used > kReadingsKept; });
    }
    // make: gives nothing when the memory cannot be read now. That is not kept, so the next use asks again.
    template <class Make> T of(const Key& key, Make&& make) {
        auto it = known_.find(key);
        if (it == known_.end()) {
            const std::optional<T> made = make();      // before it has a place: the read can end here
            if (!made) return {};
            it = known_.emplace(key, Known{*made}).first;
        }
        it->second.used = now_;
        return it->second.value;
    }

private:
    struct Known { T value; uint64_t used = 0; };
    std::map<Key, Known> known_;
    uint64_t now_ = 0;
};

// The box of all places of a stream. The extent is below 0 where they are of a kind that cannot be read.
inline own::Bounds box_of(const own::Attribute& a) {
    const own::Bounds unknown;
    const auto format = static_cast<VkFormat>(a.format);
    const bool half = format == VK_FORMAT_R16G16B16A16_SFLOAT || format == VK_FORMAT_R16G16B16_SFLOAT;
    if (!half && format != VK_FORMAT_R32G32B32_SFLOAT && format != VK_FORMAT_R32G32B32A32_SFLOAT) return unknown;
    const uint64_t size = half ? 6 : 12;
    if (!a.address || a.bytes < size) return unknown;
    float low[3] = {INFINITY, INFINITY, INFINITY}, high[3] = {-INFINITY, -INFINITY, -INFINITY};
    for (uint64_t at = 0; at + size <= a.bytes; at += a.stride) {
        float v[3];
        if (half) {
            uint16_t h[3];
            std::memcpy(h, reinterpret_cast<const void*>(a.address + at), sizeof h);
            for (int i = 0; i < 3; ++i) {
                const int e = h[i] >> 10 & 31, m = h[i] & 1023;
                v[i] = e == 31 ? INFINITY : std::ldexp(static_cast<float>(e ? 1024 + m : m), (e ? e : 1) - 25);
                if (h[i] >> 15) v[i] = -v[i];
            }
        } else std::memcpy(v, reinterpret_cast<const void*>(a.address + at), sizeof v);
        for (int i = 0; i < 3; ++i) {
            low[i] = std::min(low[i], v[i]);
            high[i] = std::max(high[i], v[i]);
        }
        if (!a.stride) break;                          // one for the whole mesh
    }
    own::Bounds b;
    for (int i = 0; i < 3; ++i) {
        b.center[i] = 0.5f * low[i] + 0.5f * high[i];
        b.extent[i] = std::max(high[i] - b.center[i], b.center[i] - low[i]);
        if (!std::isfinite(b.center[i]) || !std::isfinite(b.extent[i])) return unknown;
    }
    return b;
}

class VertexBoxes {
public:
    void begin(bool anew) { kept_.begin(anew); }
    own::Bounds of(const own::Attribute& a) {
        return kept_.of({a.address, a.bytes, a.stride, a.format}, [&]() -> std::optional<own::Bounds> {
            Reader all;
            if (!all.span(a.address, a.bytes)) return {};
            return box_of(a);
        });
    }

private:
    Kept<std::array<uint64_t, 4>, own::Bounds> kept_;
};

}  // namespace nxrt::games::ObeliskChamber::own_read
