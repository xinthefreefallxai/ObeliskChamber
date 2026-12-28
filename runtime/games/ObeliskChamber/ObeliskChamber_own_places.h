// SPDX-License-Identifier: GPL-3.0-or-later
// The places in the sun's shadow lists. Several lists can hold the same one. It is read once, and every list that names it is noted.
#pragma once

#include <cstddef>
#include <vector>

#include "ObeliskChamber_own_reader.h"

namespace nxrt::games::ObeliskChamber::own_read {

class SunPlaces {
public:
    static constexpr uint32_t kSlots = 16384, kTries = 8;
    static uint32_t home(Addr renderer, Addr transform) {
        return static_cast<uint32_t>((((renderer >> 3) * 31 + (transform >> 4)) * 11400714819323198485ull) >> 50);
    }
    void begin(uint64_t frame) { frame_ = frame; }   // never 0
    void start_row() { inserted_.clear(); }
    // Whether a list has had this place. Otherwise the caller reads it, as the instance with the number `next`.
    // maps: for each instance a bit for every list that names it. It can end before the last instance.
    bool seen(Addr renderer, Addr transform, uint32_t list, size_t next, std::vector<uint8_t>& maps) {
        const uint32_t first = home(renderer, transform);
        for (uint32_t i = 0; i < kTries; ++i) {
            const auto slot = static_cast<uint16_t>((first + i) % kSlots);
            Place& p = places_[slot];
            if (p.frame != frame_) {
                inserted_.push_back(slot);
                p = {renderer, transform, frame_, static_cast<uint32_t>(next)};
                break;
            }
            if (p.renderer == renderer && p.transform == transform) {
                note(p.instance, list, maps);
                return true;
            }
        }
        note(next, list, maps);   // with all the slots taken a place is only read again, for each list
        return false;
    }
    // A row that could not be read to its end leaves nothing behind. A later list can still supply its places.
    void undo_row(size_t instances, std::vector<uint8_t>& maps) {
        for (const uint16_t slot : inserted_) places_[slot].frame = 0;
        inserted_.clear();
        if (maps.size() > instances) maps.resize(instances);
    }

private:
    struct Place { Addr renderer, transform; uint64_t frame; uint32_t instance; };
    static void note(size_t instance, uint32_t list, std::vector<uint8_t>& maps) {
        if (maps.size() <= instance) maps.resize(instance + 1);
        maps[instance] |= static_cast<uint8_t>(1u << list);
    }
    std::vector<Place> places_{kSlots};
    std::vector<uint16_t> inserted_;
    uint64_t frame_ = 0;
};

}  // namespace nxrt::games::ObeliskChamber::own_read
