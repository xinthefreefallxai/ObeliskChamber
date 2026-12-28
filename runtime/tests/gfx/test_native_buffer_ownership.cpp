// SPDX-License-Identifier: GPL-3.0-or-later
#include <chrono>
#include <cstdio>

#include "native/buffer_policy.h"
#include "test_framework.h"

NXTEST_GROUP(gfx_native_buffer_ownership)

// A read marks its pages by words and in groups of eight. Page by page says the same, wherever it begins and ends.
NXTEST(marks_of_a_read_by_words_and_by_page) {
    std::vector<uint8_t> listed(200);
    uint32_t seed = 1;
    for (uint8_t& s : listed) {
        seed = seed * 1103515245 + 12345;
        s = (seed >> 16) % 3 ? 0 : static_cast<uint8_t>(seed >> 20);
    }
    std::fill_n(listed.begin() + 64, 40, uint8_t{0});    // whole groups without a listed page, and with nothing else
    std::fill_n(listed.begin() + 104, 24, uint8_t{0x81});
    int wrong = 0;
    for (uint64_t first = 0; first < listed.size(); ++first)
        for (uint64_t last = first; last < listed.size(); ++last) {
            std::vector<uint64_t> words(4, 0x10), pages = words;
            native_buffer::mark_read<true>({first, last}, words);
            native_buffer::mark_read<false>({first, last}, pages);
            const auto bit = static_cast<uint8_t>(1u << (first + last) % 8);
            auto grouped = listed, single = listed;
            native_buffer::sig_mark_listed(grouped.data(), first, last, bit);
            for (uint64_t p = first; p <= last; ++p)
                if (single[p]) single[p] |= bit;
            wrong += words != pages || grouped != single;
        }
    CHECK_EQ(wrong, 0);
    // What it costs, for the record.
    std::vector<uint64_t> bits(1024);
    std::vector<uint8_t> none(65536);
    for (const uint64_t n : {4, 32, 128, 512}) {
        double ns[2] = {};
        for (const bool by_words : {false, true}) {
            const auto t0 = std::chrono::steady_clock::now();
            for (uint64_t i = 0; i < 20000; ++i) {
                const uint64_t first = i * 67 % 60000;
                if (by_words) {
                    native_buffer::mark_read<true>({first, first + n - 1}, bits);
                    native_buffer::sig_mark_listed(none.data(), first, first + n - 1, 1);
                } else {
                    native_buffer::mark_read<false>({first, first + n - 1}, bits);
                    for (uint64_t p = first; p < first + n; ++p)
                        if (none[p]) none[p] |= 1;
                }
            }
            ns[by_words] = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t0).count() / 20000;
        }
        std::printf("    %llu pages: %.0f ns by page, %.0f ns by words\n", static_cast<unsigned long long>(n), ns[0], ns[1]);
    }
}
