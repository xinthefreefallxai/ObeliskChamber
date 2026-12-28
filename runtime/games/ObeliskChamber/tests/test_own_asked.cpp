// SPDX-License-Identifier: GPL-3.0-or-later
// What a reading of the game's memory remembers about it (own_read::Asked): which blocks may be read, and when it has to forget that.
#include <windows.h>

#include <memory>
#include <vector>

#include "ObeliskChamber_own_reader.h"
#include "test_framework.h"
NXTEST_GROUP(gfx_own_asked)

using namespace nxrt;
using namespace nxrt::games::ObeliskChamber;
using own_read::Addr;

// One question for a block of 64 KiB, and none of it in the next reading.
NXTEST(blocks_of_memory_are_asked_for_once) {
    constexpr uint64_t kBlock = own_read::Asked::kBlock;
    static_assert(kBlock == mem::kAllocGranularity);
    static std::vector<Addr> asked;
    static Addr bad;
    uint64_t now = 7;                                  // what changes() says
    asked.clear();
    bad = 0;
    const auto ask = [](Addr at, uint64_t bytes) {
        CHECK(at % kBlock == 0 && bytes == kBlock);
        asked.push_back(at / kBlock);
        return at / kBlock != bad;
    };
    const auto a = std::make_unique<own_read::Asked>();
    a->start();
    const Addr base = 0x100 * kBlock;
    CHECK(a->holds(base, 1, now, ask) && a->holds(base + kBlock - 8, 8, now, ask) && a->holds(base, kBlock, now, ask));
    CHECK(asked == std::vector<Addr>{0x100});
    CHECK(a->holds(base + kBlock - 8, 9, now, ask)); // one byte in the next block
    CHECK((asked == std::vector<Addr>{0x100, 0x101}));
    bad = 0x102;
    CHECK(!a->holds(base + 2 * kBlock - 4, 8, now, ask) && !a->holds(base + 2 * kBlock, 8, now, ask));
    CHECK((asked == std::vector<Addr>{0x100, 0x101, 0x102}));   // a no is remembered too
    CHECK(a->holds(base + kBlock, 8, now, ask));
    bad = 0x100;
    CHECK(a->holds(base, 8, now, ask)); // still this reading
    a->start();
    CHECK(!a->holds(base, 8, now, ask)); // the next one asks again
    CHECK_EQ(asked.size(), size_t{4});
    bad = 0;
    const Addr twin = base + kBlock + 512 * kBlock;    // these two take each other's place
    a->start();
    asked.clear();
    CHECK(a->holds(base + kBlock, 8, now, ask) && a->holds(twin, 8, now, ask) && a->holds(base + kBlock, 8, now, ask));
    CHECK_EQ(asked.size(), size_t{3});
    CHECK(!a->holds(0, 8, now, ask) && !a->holds(base, 0, now, ask) && !a->holds(base, kBlock + 1, now, ask) && !a->holds(UINT64_MAX - 4, 8, now, ask));
    CHECK_EQ(asked.size(), size_t{3});
    CHECK(a->holds(base + kBlock, 8, now, ask));
    CHECK_EQ(asked.size(), size_t{3});
    ++now;                                             // memory was given back, or the card wrote something, in the middle of the reading
    bad = 0x101;
    CHECK(!a->holds(base + kBlock, 8, now, ask) && !a->holds(base + kBlock, 8, now, ask));
    CHECK_EQ(asked.size(), size_t{4});
}

// With real memory of the game: a page that is given back, and one that the graphics card has written, count at once and without a new reading.
NXTEST(answers_are_forgotten_when_memory_changes) {
    namespace ww = mem::ww;
    constexpr uint64_t kBlock = own_read::Asked::kBlock, kPages = kBlock / mem::kPage;
    mem::shutdown();
    REQUIRE(mem::init() && mem::heap_create(64ull << 20) && mem::heap_commit(0, 4 * kBlock));
    ww::Region* const r = ww::region_create(mem::kHeapBase, 4 * kBlock);
    REQUIRE(r);
    const auto a = std::make_unique<own_read::Asked>();
    a->start();
    const auto holds = [&](uint64_t block) { return a->holds(mem::kHeapBase + block * kBlock, 8, own_read::Asked::changes(), mem::recording_readable); };
    for (uint64_t b = 0; b < 4; ++b) {
        *reinterpret_cast<volatile uint32_t*>(mem::kHeapBase + b * kBlock) = 1;
        CHECK(holds(b));
    }
    CHECK(mem::heap_decommit(3 * mem::kPage, mem::kPage));
    CHECK(!holds(0));                                  // not whole any more
    CHECK(mem::recording_readable(mem::kHeapBase, 8)); // but this part of it is there
    CHECK(holds(1) && holds(2) && holds(3));
    REQUIRE(ww::arm(r, kPages + 5, 1) && ww::guard(r, kPages + 5, 1));
    CHECK(!holds(1));
    CHECK(holds(2) && holds(3));
    ww::unguard(r, kPages + 5, 1);
    a->start();
    CHECK(holds(1));
    ww::region_destroy(r);
    mem::shutdown();
}
