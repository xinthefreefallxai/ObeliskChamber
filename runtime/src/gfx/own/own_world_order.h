// SPDX-License-Identifier: GPL-3.0-or-later
// The order of WorldPart's draws. Things with equal geometry must lie together, and in the same order in each frame. Comparing whole geometries
// inside a sort takes most of its time, so each one gets a number that sorts as it does, and keeps it for as long as it is in use.
#pragma once
#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <tuple>
#include <utility>
#include <vector>

#include "nxrt/own_geometry.h"

namespace nxrt::own {

inline auto attribute_key(const Attribute& a) { return std::tie(a.address, a.bytes, a.stride, a.format); }
inline auto geometry_key(const Geometry& g) {
    return std::tuple(g.position.format, g.normal.format, g.uv.format, g.uv2.format, g.tangent.format, g.strip, attribute_key(g.position), attribute_key(g.normal),
                      attribute_key(g.uv), attribute_key(g.uv2), attribute_key(g.tangent), attribute_key(g.pivot), g.index_address, g.index_count, g.index_size, g.base_vertex);
}

// Sorts by look, then by geometry, then as the list has them. look: below 16. rank: far below 2^28, as a scene has 65,536 draws at most
// (ObeliskChamber_own_reader.h) and no more than four times the numbers in use are known.
inline uint64_t order_key(uint32_t look, uint32_t rank, uint32_t index) { return uint64_t{look} << 60 | uint64_t{rank} << 32 | index; }

// Sorts keys that were made in the order of their index. ranks: more than any rank in them. Digit by digit in two passes, which for a scene takes a tenth of the
// time that comparing takes: every key is only moved, and those that are equal but for their index stay as they came. other: kept for its memory.
inline void sort_order(std::vector<uint64_t>& keys, std::vector<uint64_t>& other, size_t ranks) {
    constexpr uint32_t kDigit = 11, kLook = 4;
    const uint32_t rank_bits = static_cast<uint32_t>(std::bit_width(ranks)), bits = rank_bits + kLook, low = (bits + 1) / 2;
    if (bits > 2 * kDigit) return std::sort(keys.begin(), keys.end());
    const auto digits = [&](uint64_t key) { return static_cast<uint32_t>(key >> 60) << rank_bits | (static_cast<uint32_t>(key >> 32) & 0x0fffffffu); };
    const uint32_t mask = (1u << low) - 1;
    std::array<uint32_t, 1u << kDigit> first = {}, second = {};   // how many there are of each digit, then where the next one goes
    for (const uint64_t key : keys) {
        const uint32_t d = digits(key);
        ++first[d & mask];
        ++second[d >> low];
    }
    uint32_t a = 0, b = 0;
    for (uint32_t i = 0; i <= mask; ++i) a += std::exchange(first[i], a);
    for (uint32_t i = 0; i < 1u << (bits - low); ++i) b += std::exchange(second[i], b);
    other.resize(keys.size());
    for (const uint64_t key : keys) other[first[digits(key) & mask]++] = key;
    for (const uint64_t key : other) keys[second[digits(key) >> low]++] = key;
}

class GeometryNumbers {
public:
    // Before a frame's first number. Forgets all once most are of places left behind: the numbers of a frame come from the calls after this one.
    void begin() {
        if (known_.size() > kFew && known_.size() > 4 * used_) *this = {};
        ++frame_;
        used_ = 0;
    }
    // Equal for equal geometry. guess: what this place in the list had in the frame before, mostly right. It is looked at first and then set.
    uint32_t number(const Geometry& g, uint32_t& guess) {
        uint32_t n = guess;
        if (n >= known_.size() || known_[n].geometry != g) n = find(g);
        if (std::exchange(known_[n].frame, frame_) != frame_) ++used_;
        return guess = n;
    }
    // After a frame's last number: rank() then sorts as geometry_key does.
    void settle() {
        if (sorted_.size() == known_.size()) return;
        const auto before = [&](uint32_t a, uint32_t b) { return geometry_key(known_[a].geometry) < geometry_key(known_[b].geometry); };
        const auto old = static_cast<std::ptrdiff_t>(sorted_.size());
        for (auto n = static_cast<uint32_t>(old); n < known_.size(); ++n) sorted_.push_back(n);
        std::sort(sorted_.begin() + old, sorted_.end(), before);
        std::inplace_merge(sorted_.begin(), sorted_.begin() + old, sorted_.end(), before);
        for (uint32_t i = 0; i < sorted_.size(); ++i) known_[sorted_[i]].rank = i;
    }
    uint32_t rank(uint32_t number) const { return known_[number].rank; }
    size_t size() const { return known_.size(); }

private:
    static constexpr size_t kFew = 4096;
    static constexpr uint32_t kNone = ~0u;
    struct Known { Geometry geometry; uint32_t rank = 0; uint64_t frame = 0; };

    static size_t hash(const Geometry& g) {
        uint64_t h = (g.index_address ^ uint64_t{g.index_count} << 40) * 0x9e3779b97f4a7c15ull;
        h = (h ^ h >> 32 ^ g.position.address ^ static_cast<uint64_t>(static_cast<uint32_t>(g.base_vertex)) << 32) * 0xff51afd7ed558ccdull;
        return static_cast<size_t>(h ^ h >> 33);
    }
    uint32_t find(const Geometry& g) {
        if (2 * (known_.size() + 1) > table_.size()) {
            table_.assign(std::max<size_t>(1024, 2 * table_.size()), kNone);
            for (uint32_t n = 0; n < known_.size(); ++n) table_[place(known_[n].geometry)] = n;
        }
        uint32_t& at = table_[place(g)];
        if (at == kNone) {
            at = static_cast<uint32_t>(known_.size());
            known_.push_back({g});
        }
        return at;
    }
    size_t place(const Geometry& g) const {     // where it is in the table, or would be
        const size_t mask = table_.size() - 1;
        size_t i = hash(g) & mask;
        while (table_[i] != kNone && known_[table_[i]].geometry != g) i = (i + 1) & mask;
        return i;
    }

    std::vector<Known> known_;                  // by number
    std::vector<uint32_t> sorted_;              // the numbers, by geometry_key
    std::vector<uint32_t> table_;               // the numbers, by hash. Its size is a power of two
    uint64_t frame_ = 0;
    size_t used_ = 0;                           // numbers given out since begin
};

}  // namespace nxrt::own
