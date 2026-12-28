// SPDX-License-Identifier: GPL-3.0-or-later
// The place that the game shows: the layout files that somebody uses, not those that are only kept.
#include "ObeliskChamber_own_where.h"
#include "test_framework.h"
NXTEST_GROUP(gfx_own_where)

using namespace nxrt::games::ObeliskChamber::own_read;

NXTEST(places_in_use_only) {
    struct File { alignas(8) uint8_t bytes[1024] = {}; };
    struct Game {
        alignas(8) uint8_t graphics[14000] = {}, system[64] = {}, files[4400] = {};
        File file[6];
        Addr list[7] = {};
    };
    const auto g = std::make_unique<Game>();
    const auto put = [](uint8_t* at, const auto& v) { std::memcpy(at, &v, sizeof v); };
    const auto address = [](const void* p) { return reinterpret_cast<Addr>(p); };
    const struct { const char* name; int32_t users; } files[] = {{"Contents:/Map/B.mapl", 1}, {"Contents:/Map/Before.mapl", 0}, {"Contents:/Map/A__night.mapl", 3},
                                                                 {"Contents:/Map/A.model", 2}, {"", 1}, {"Contents:/Map/A.mapl.other", 1}};
    for (size_t i = 0; i < std::size(files); ++i) {
        std::memcpy(g->file[i].bytes + 16, files[i].name, std::strlen(files[i].name));
        put(g->file[i].bytes + 760, files[i].users);
        g->list[i] = address(&g->file[i]);
    }
    std::memset(g->file[4].bytes + 16, 'x', 256);   // a name without an end
    put(g->graphics + 13432, address(g->system));
    put(g->system + 8, address(g->files));
    put(g->files + 4328, address(g->list));
    put(g->files + 4336, address(g->list + 7));     // the last one is gone
    CHECK(places_in_use(address(g->graphics)) == (std::vector<std::string>{"Map/A__night.mapl", "Map/B.mapl"}));
    put(g->files + 4336, address(g->list) - 8);
    CHECK(places_in_use(address(g->graphics)).empty());
    CHECK(places_in_use(0).empty());
}
