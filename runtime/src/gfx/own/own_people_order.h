// SPDX-License-Identifier: GPL-3.0-or-later
// The order in which CharactersPart draws. Two numbers for each mesh hold most of it, so sorting seldom has to compare whole skins.
#pragma once
#include <bit>
#include <cstdint>
#include <utility>
#include <vector>

#include "nxrt/own_characters.h"

namespace nxrt::own {

// Numbers that sort as the keys do, for a list with few different ones: the vertex formats of the people's meshes.
template <class Key> class KeyRanks {
public:
    void clear() { kinds_.clear(), last_ = 0; }
    // Returns which kind it is. The key stays where it is until settle.
    uint32_t add(const Key& key) {
        if (last_ >= kinds_.size() || *kinds_[last_].first != key) {     // seldom: equal ones mostly follow each other
            for (last_ = 0; last_ < kinds_.size() && *kinds_[last_].first != key;) ++last_;
            if (last_ == kinds_.size()) kinds_.emplace_back(&key, 0);
        }
        return last_;
    }
    void settle() {
        for (auto& [key, rank] : kinds_)
            for (const auto& other : kinds_) rank += *other.first < *key;
    }
    uint32_t rank(uint32_t kind) const { return kinds_[kind].second; }   // after settle

private:
    std::vector<std::pair<const Key*, uint32_t>> kinds_;
    uint32_t last_ = 0;
};

// Solids, their back-face outlines, then sorted transparency, far to near, and its outlines. Before what only the sun has, what only lamps have, what is only in
// the silhouettes, and the hidden fine shapes. Equal transparent depths keep list order.
struct PeopleOrder {
    uint64_t first = 0, second = 0;
    uint32_t index = 0;                   // in the scene's list

    // formats: a number that sorts as the skin's vertex formats do.
    PeopleOrder(const CharacterMesh& m, uint32_t formats, uint32_t index) : index(index) {
        const uint64_t group = m.sun_maps ? 1 : m.lamp_maps ? 2 : 0;   // the visible ones, those that the sun has, and those only for lamps
        first = uint64_t{m.fine_only} << 54 | uint64_t{m.mask_only} << 53 | group << 51 | uint64_t{m.sun_maps} << 43 | uint64_t{m.lamp_maps} << 35 |
                uint64_t{m.blended} << 34 | uint64_t{!m.blended && !m.scenery} << 33 | uint64_t{m.outline} << 32 | (m.blended ? 0 : formats);
        const auto depth = std::bit_cast<uint32_t>(m.depth + 0.0f);    // no negative zero
        second = m.blended ? depth >> 31 ? ~depth : depth | 1u << 31 : m.skin.geometry.position.address;
    }
    // skins: whether the skin at one place in the list comes before the one at another. Asked where the numbers are alike.
    template <class Skins> bool before(const PeopleOrder& o, const Skins& skins) const {
        if (first != o.first) return first < o.first;
        if (second != o.second) return second < o.second;
        if (!(first >> 34 & 1)) {
            if (skins(index, o.index)) return true;
            if (skins(o.index, index)) return false;
        }
        return index < o.index;
    }
};

}  // namespace nxrt::own
