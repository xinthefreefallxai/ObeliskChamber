// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <vector>

namespace native_buffer {
inline void bit_put(std::vector<uint64_t>& v, uint64_t i, bool on) {
    if (on) v[static_cast<size_t>(i >> 6)] |= uint64_t{1} << (i & 63);
    else v[static_cast<size_t>(i >> 6)] &= ~(uint64_t{1} << (i & 63));
}

// ---- page ranges ----
// A read covers every page it touches, partial edge pages included: a page shared with neighbouring data is read (and
// wanted, and must be valid) as a whole. size must be non-zero.
struct Pages {
    uint64_t first = 0, last = 0;   // inclusive
    uint64_t count() const { return last - first + 1; }
    bool operator==(const Pages&) const = default;
};

// Render-thread-owned used/want bits only. The range is nonempty and has
// already fits in the mirror. Preserve unrelated bits in both boundary
// words, including when the whole read fits in a single word. This is
// independent of write-watch validity, hot-copy membership and GPU writes.
template <bool WordMarks>
inline void mark_read(const Pages& r, std::vector<uint64_t>& bits) {
    if constexpr (WordMarks) {
        const size_t first = static_cast<size_t>(r.first >> 6);
        const size_t last = static_cast<size_t>(r.last >> 6);
        const uint64_t lo = ~uint64_t{0} << (r.first & 63);
        const uint64_t hi = ~uint64_t{0} >> (63 - (r.last & 63));
        if (first == last) {
            bits[first] |= lo & hi;
            return;
        }
        bits[first] |= lo;
        std::fill(bits.data() + first + 1, bits.data() + last, ~uint64_t{0});
        bits[last] |= hi;
    } else {
        for (uint64_t p = r.first; p <= r.last; ++p) bit_put(bits, p, true);
    }
}

constexpr uint64_t kEachByte = 0x0101010101010101ull, kHighBits = 0x8080808080808080ull;
// 0x80 in every byte of v that is not zero (0x7f + 0x7f does not carry into the next byte).
inline uint64_t nonzero_bytes(uint64_t v) { return (((v & ~kHighBits) + ~kHighBits) | v) & kHighBits; }
// Device read: for p in [first, last], if (sig[p]) sig[p] |= sb.
inline void sig_mark_listed(uint8_t* sig, uint64_t first, uint64_t last, uint8_t sb) {
    uint64_t p = first;
    for (; last + 1 - p >= 8; p += 8) {
        uint64_t v;
        std::memcpy(&v, sig + p, 8);
        if (!v) continue;
        const uint64_t nv = v | (nonzero_bytes(v) >> 7) * sb;
        if (nv != v) std::memcpy(sig + p, &nv, 8);
    }
    for (; p <= last; ++p) if (sig[p]) sig[p] |= sb;
}

} // namespace native_buffer
