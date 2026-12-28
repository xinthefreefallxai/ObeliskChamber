// SPDX-License-Identifier: GPL-3.0-or-later
// What stays of a recorded pass whose draws are left out: every record that is no setting, and of several settings of the same thing the
// last one, in the order they were recorded. A pass has thousands of settings but only some dozen things that are set, so each thing has
// one place, and only the places are put in order at the end. Nothing here touches a record: it only holds where one is.
#pragma once

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace nxrt::nvn::be::gpu {

class LastSettings {
public:
    struct Kept {
        const uint8_t* at = nullptr;
        uint32_t order = 0;
        bool setting = false;
        bool samples = false;            // a count of samples that is reported
    };

    void clear() {
        for (const uint32_t i : used_) slots_[i].key = 0;
        used_.clear();
        others_.clear();
        next_ = 0;
    }
    // key: what it sets. Not 0
    void set(uint64_t key, const uint8_t* at) {
        size_t i = place(key);
        if (slots_[i].key != key) {
            if (used_.size() * 2 >= slots_.size()) {
                grow();
                i = place(key);
            }
            used_.push_back(static_cast<uint32_t>(i));
            slots_[i].key = key;
        }
        slots_[i].at = at;
        slots_[i].order = next_++;
    }
    void keep(const uint8_t* at, bool samples = false) { others_.push_back({at, next_++, false, samples}); }

    // All that stays, in order. Until the next clear().
    const std::vector<Kept>& in_order() {
        out_.assign(others_.begin(), others_.end());
        for (const uint32_t i : used_) out_.push_back({slots_[i].at, slots_[i].order, true, false});
        std::sort(out_.begin(), out_.end(), [](const Kept& a, const Kept& b) { return a.order < b.order; });
        return out_;
    }
    // How many places the slowest look-up goes through: the keys are to be spread well.
    size_t longest_look() const {
        size_t most = 0;
        for (const uint32_t i : used_) most = std::max(most, ((i - home(slots_[i].key)) & (slots_.size() - 1)) + 1);
        return most;
    }

private:
    struct Slot {
        uint64_t key = 0;                // 0: free
        const uint8_t* at = nullptr;
        uint32_t order = 0;
    };
    std::vector<Slot> slots_ = std::vector<Slot>(256);   // a power of two, at most half full
    std::vector<uint32_t> used_;
    std::vector<Kept> others_, out_;
    uint32_t next_ = 0;

    // The top bits of the product (Knuth, multiplicative hashing; 2^64 / golden ratio): only they depend on every bit of the key, and what is set
    // (the operation) is in the key's high bits.
    size_t home(uint64_t key) const { return static_cast<size_t>((key * 0x9E3779B97F4A7C15ull) >> (std::countl_zero(uint64_t{slots_.size()}) + 1)); }
    size_t place(uint64_t key) const {   // the key's, or the free one it would get
        const size_t mask = slots_.size() - 1;
        size_t i = home(key);
        while (slots_[i].key && slots_[i].key != key) i = (i + 1) & mask;
        return i;
    }
    void grow() {
        std::vector<Slot> old(slots_.size() * 2);
        old.swap(slots_);
        for (uint32_t& u : used_) {
            const Slot s = old[u];
            const size_t i = place(s.key);
            slots_[i] = s;
            u = static_cast<uint32_t>(i);
        }
    }
};

}  // namespace nxrt::nvn::be::gpu
