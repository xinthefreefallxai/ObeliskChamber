// SPDX-License-Identifier: GPL-3.0-or-later
// [gfx] own_mark_key: which place the game shows. Its lists of what stands in a place are files, and its file service knows for each file how many use it. Files
// that were read before stay in memory without a user, so the ones read last say nothing.
#pragma once
#include <algorithm>
#include <string>
#include <vector>

#include "ObeliskChamber_own_reader.h"

namespace nxrt::games::ObeliskChamber::own_read {

// The lists in use, as the game names them. A place can be put together from several. graphics: the game's graphics object. Empty: none, or not as we know it.
inline std::vector<std::string> places_in_use(Addr graphics) {
    constexpr uint64_t kMostFiles = 65536;
    constexpr std::string_view kList = ".mapl", kRoot = "Contents:/";
    std::vector<std::string> out;
    Reader r;
    const Addr files = r.ptr(r.ptr(graphics, 13432), 8), first = r.ptr(files, 4328), end = r.ptr(files, 4336);
    if (!r.ok || end < first || (end - first) % 8 || (end - first) / 8 > kMostFiles) return out;
    for (Addr at = first; at < end; at += 8) {
        Reader one;                          // a file can go while we look: the others are still right
        const Addr file = one.ptr(at, 0);
        if (one.get<int32_t>(file, 760) <= 0) continue;
        const auto text = one.get<std::array<char, 256>>(file, 16);
        if (!one.ok) continue;
        std::string_view name(text.data(), std::find(text.begin(), text.end(), '\0') - text.begin());
        if (!name.ends_with(kList)) continue;
        if (name.starts_with(kRoot)) name.remove_prefix(kRoot.size());
        out.emplace_back(name);
    }
    std::sort(out.begin(), out.end());
    return out;
}

}  // namespace nxrt::games::ObeliskChamber::own_read
