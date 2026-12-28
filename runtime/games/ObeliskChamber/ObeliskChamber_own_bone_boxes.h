// SPDX-License-Identifier: GPL-3.0-or-later
// Which part of a bent shape each of its bones moves (own::BoneBox), from the shape's vertices. They do not change, so it is worked out once.
#pragma once

#include <volk.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <atomic>
#include <limits>
#include <map>
#include <memory>
#include <vector>

#include "ObeliskChamber_own_reader.h"
#include "nxrt/log.h"
#include "nxrt/own_characters.h"

namespace nxrt::games::ObeliskChamber::own_read {

namespace bone_boxes {
inline float half(uint16_t h) {
    const uint32_t size = h & 0x7fff;
    const float v = size >= 0x7c00 ? std::numeric_limits<float>::quiet_NaN() : size < 1024 ? static_cast<float>(size) * 0x1p-24f : std::bit_cast<float>((size << 13) + (112u << 23));
    return h & 0x8000 ? -v : v;
}
// Numbers of a vertex: as many as there are, and what each takes. 0 bytes: a format that is not known here.
struct Format { uint32_t count = 0, bytes = 0; bool real = false; };
inline Format format(uint32_t f) {
    switch (static_cast<VkFormat>(f)) {
        case VK_FORMAT_R32G32B32_SFLOAT: return {3, 4, true};
        case VK_FORMAT_R32G32B32A32_SFLOAT: return {4, 4, true};
        case VK_FORMAT_R32G32_SFLOAT: return {2, 4, true};
        case VK_FORMAT_R16G16B16_SFLOAT: return {3, 2, true};
        case VK_FORMAT_R16G16B16A16_SFLOAT: return {4, 2, true};
        case VK_FORMAT_R16G16_SFLOAT: return {2, 2, true};
        case VK_FORMAT_R8_UINT: case VK_FORMAT_R8_UNORM: return {1, 1};
        case VK_FORMAT_R8G8_UINT: case VK_FORMAT_R8G8_UNORM: return {2, 1};
        case VK_FORMAT_R8G8B8_UINT: case VK_FORMAT_R8G8B8_UNORM: return {3, 1};
        case VK_FORMAT_R8G8B8A8_UINT: case VK_FORMAT_R8G8B8A8_UNORM: return {4, 1};
        case VK_FORMAT_R16_UINT: case VK_FORMAT_R16_UNORM: return {1, 2};
        case VK_FORMAT_R16G16_UINT: case VK_FORMAT_R16G16_UNORM: return {2, 2};
        case VK_FORMAT_R16G16B16_UINT: case VK_FORMAT_R16G16B16_UNORM: return {3, 2};
        case VK_FORMAT_R16G16B16A16_UINT: case VK_FORMAT_R16G16B16A16_UNORM: return {4, 2};
        default: return {};
    }
}
inline float number(const uint8_t* at, const Format& f) {   // a whole one as it stands: of weights only whether there is one counts
    if (f.bytes == 1) return *at;
    if (f.bytes == 4) {
        float v;
        std::memcpy(&v, at, 4);
        return v;
    }
    uint16_t v;
    std::memcpy(&v, at, 2);
    return f.real ? half(v) : v;
}
inline constexpr uint32_t kMostVertices = 65536;
inline uint32_t vertices(const own::Attribute& a, const Format& f) {
    const uint64_t size = uint64_t{f.count} * f.bytes;
    if (!a.address || !size || a.stride < size || a.bytes < size) return 0;
    return static_cast<uint32_t>(std::min<uint64_t>((a.bytes - size) / a.stride + 1, kMostVertices + 1));
}
// How many vertices a shape has, or more than kMostVertices. 0: none, or it cannot be read.
inline uint32_t vertices(const own::Skin& skin, uint32_t influences) {
    const auto &p = skin.geometry.position, &j = skin.joints, &w = skin.weights;
    const uint32_t count = std::min(vertices(p, format(p.format)), vertices(j, format(j.format)));
    return influences > 1 ? std::min(count, vertices(w, format(w.format))) : count;
}
}  // namespace bone_boxes

// Null: not known, for example a format that no shape has had yet, or more vertices than we look at.
inline std::shared_ptr<const std::vector<own::BoneBox>> make_bone_boxes(Reader& r, const own::Skin& skin, uint32_t influences, uint32_t bones) {
    using namespace bone_boxes;
    const auto &p = skin.geometry.position, &j = skin.joints, &w = skin.weights;
    const Format fp = format(p.format), fj = format(j.format), fw = influences > 1 ? format(w.format) : Format{4, 0};
    if (!influences || influences > 4 || !fp.real || fp.count < 3 || !fj.bytes || fj.real || fj.count < influences || fw.count < influences) return {};
    const uint32_t count = vertices(skin, influences);
    if (!count || count > kMostVertices || !bones || bones > 65536) return {};
    const auto span = [&](const own::Attribute& a, const Format& f) { return r.span(a.address, uint64_t{count - 1} * a.stride + f.count * f.bytes); };
    if (!span(p, fp) || !span(j, fj) || (influences > 1 && !span(w, fw))) return {};
    struct Box { std::array<float, 3> low = {1e30f, 1e30f, 1e30f}, high = {-1e30f, -1e30f, -1e30f}; };
    std::vector<Box> boxes(bones);
    const auto* at_p = reinterpret_cast<const uint8_t*>(p.address);
    const auto* at_j = reinterpret_cast<const uint8_t*>(j.address);
    const auto* at_w = reinterpret_cast<const uint8_t*>(w.address);
    for (uint32_t i = 0; i < count; ++i, at_p += p.stride, at_j += j.stride) {
        float v[3];
        for (uint32_t k = 0; k < 3; ++k)
            if (!std::isfinite(v[k] = number(at_p + k * fp.bytes, fp))) return {};
        for (uint32_t k = 0; k < influences; ++k) {
            if (influences > 1 && number(at_w + uint64_t{i} * w.stride + k * fw.bytes, fw) == 0) continue;
            const auto bone = static_cast<uint32_t>(number(at_j + k * fj.bytes, fj));
            if (bone >= bones) return {};
            auto& b = boxes[bone];
            for (uint32_t a = 0; a < 3; ++a) {
                b.low[a] = std::min(b.low[a], v[a]);
                b.high[a] = std::max(b.high[a], v[a]);
            }
        }
    }
    auto out = std::make_shared<std::vector<own::BoneBox>>();
    for (uint32_t i = 0; i < bones; ++i) {
        const auto& b = boxes[i];
        if (b.low[0] > b.high[0]) continue;
        own::BoneBox box{i};
        for (uint32_t a = 0; a < 3; ++a) {
            box.bounds.center[a] = 0.5f * (b.low[a] + b.high[a]);
            box.bounds.extent[a] = 0.5f * (b.high[a] - b.low[a]) + 1e-5f;    // more than rounding
        }
        out->push_back(box);
    }
    if (out->empty()) return {};
    return out;
}

// Those of the shapes met so far. A shape is known by where its vertices and joints are; the game can put another one there, so some of them are
// compared as well.
class KnownBoneBoxes {
public:
    // Once this many vertices of new shapes were gone through in a frame, the others have the wider boxes until it is their turn.
    inline static uint32_t most = 32768;
    void next_frame() { left_ = most; }
    std::shared_ptr<const std::vector<own::BoneBox>> of(const own::CharacterMesh& m) {
        const auto &p = m.skin.geometry.position, &j = m.skin.joints, &w = m.skin.weights;
        if (!m.pose.influences || !p.address || !j.address) return {};
        Mark mark{p, j, w, 0};
        Reader r;
        if (!sample(r, p, mark.sum) || !sample(r, j, mark.sum) || (m.pose.influences > 1 && !sample(r, w, mark.sum))) return {};
        const Key key{p.address, j.address, uint64_t{m.pose.influences} << 32 | m.pose.count};
        if (const auto it = known_.find(key); it != known_.end() && it->second.mark == mark) return it->second.boxes;
        if (!left_) return {};
        const uint32_t count = bone_boxes::vertices(m.skin, m.pose.influences);
        left_ -= std::min(left_, std::max(count, 1u));
        auto boxes = make_bone_boxes(r, m.skin, m.pose.influences, m.pose.count);
        static std::atomic<uint32_t> told{0};
        if (!boxes && told++ < 3)
            NXLOG_I("own", "where each bone moves a shape is not known (formats %u, %u, %u, %u vertices): its shadow from lamps costs more", p.format, j.format, w.format, count);
        if (known_.size() >= 512) known_.clear();
        known_[key] = {mark, boxes};
        return boxes;
    }

private:
    struct Mark {
        own::Attribute position, joints, weights;
        uint64_t sum;
        bool operator==(const Mark&) const = default;
    };
    struct Entry {
        Mark mark;
        std::shared_ptr<const std::vector<own::BoneBox>> boxes;
    };
    static bool sample(Reader& r, const own::Attribute& a, uint64_t& sum) {
        constexpr uint64_t kPlaces = 5;
        if (a.bytes < 8 || !r.span(a.address, a.bytes)) return false;
        for (uint64_t i = 0; i < kPlaces; ++i) {
            uint64_t v;
            std::memcpy(&v, reinterpret_cast<const uint8_t*>(a.address) + (a.bytes - 8) * i / (kPlaces - 1), 8);
            sum = (sum ^ v) * 0x100000001b3ull + (sum >> 29);
        }
        return true;
    }
    using Key = std::array<uint64_t, 3>;                  // where the places and the joints are, how many bones a vertex has and how many there are
    std::map<Key, Entry> known_;
    uint32_t left_ = most;
};

}  // namespace nxrt::games::ObeliskChamber::own_read
