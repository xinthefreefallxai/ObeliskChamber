// SPDX-License-Identifier: GPL-3.0-or-later
// Where the shapes of a picture lie, asked for once. The sun's maps, the scene, the people and the motion picture draw the same shapes one after another,
// and each needs the Vulkan buffer of every address. To find it costs a walk over the pages it spans.
#pragma once
#include <volk.h>

#include <bit>
#include <cstdint>
#include <vector>

namespace nxrt::own {

struct Range {
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceSize offset = 0;
    bool ok = false;
};
// The Vulkan buffer that holds `bytes` bytes of vertex or index data at a game address.
using Resolve = Range (*)(uint64_t address, uint64_t bytes, bool index);

// The answers of one stretch of recording in which nobody else records. What could not be found is asked for again. For the thread that records.
class Lookups {
public:
    // All are forgotten: the game may have moved what lies there, or its copy on the card is another one now.
    void begin() {
        if (table_.empty()) table_.resize(1024);
        if (!++round_) {                  // it went round: nothing old may look new
            for (Entry& e : table_) e.round = 0;
            round_ = 1;
        }
        used_ = 0;
    }
    Range find(Resolve ask, uint64_t address, uint64_t bytes, bool index) {
        if (table_.empty()) return ask(address, bytes, index);
        Entry* e = place(address, bytes, index);
        if (e->round == round_) return e->range;
        const Range r = ask(address, bytes, index);
        if (!r.ok) return r;
        *e = {address, bytes, r, round_, index};
        if (++used_ * 2 > table_.size()) grow();
        return r;
    }

private:
    struct Entry {
        uint64_t address = 0, bytes = 0;
        Range range;
        uint32_t round = 0;               // 0: never used
        bool index = false;
    };
    Entry* place(uint64_t address, uint64_t bytes, bool index) {
        const uint64_t h = (address ^ bytes << 40 ^ uint64_t{index} << 63) * 0x9E3779B97F4A7C15ull;
        for (size_t i = h >> (std::countl_zero(table_.size()) + 1);; ++i) {   // the top bits: all of a question count in them
            Entry& e = table_[i & (table_.size() - 1)];
            if (e.round != round_ || (e.address == address && e.bytes == bytes && e.index == index)) return &e;
        }
    }
    void grow() {
        std::vector<Entry> old(table_.size() * 2);
        old.swap(table_);
        for (const Entry& e : old)
            if (e.round == round_) *place(e.address, e.bytes, e.index) = e;
    }
    std::vector<Entry> table_;            // a power of two, at most half full
    size_t used_ = 0;
    uint32_t round_ = 0;
};

// What a part asks (Context::resolve).
struct Lookup {
    Resolve ask = nullptr;
    Lookups* kept = nullptr;              // null: each question is asked
    Range operator()(uint64_t address, uint64_t bytes, bool index) const { return kept ? kept->find(ask, address, bytes, index) : ask(address, bytes, index); }
};
}  // namespace nxrt::own
