// SPDX-License-Identifier: GPL-3.0-or-later
// The runtime's map_cross_file_target (runtime/src/core/interp/cross_file_jumps.h, the function the guest interpreter uses) behind a line protocol, for
// cross_file_jumps_check.py, which compares it with Set up's and the lifter's Python versions.
//   stdin:  "L n" then n lines "base layout_offset size" (hex), then query lines "Q pc target" (hex); "L" again starts a new layout
//   stdout: one hex result per query
#include "../../src/core/interp/cross_file_jumps.h"

#include <cinttypes>
#include <cstdio>
#include <vector>

int main() {
    std::vector<nxi::CodeFileSpan> spans;
    char kind[4];
    while (std::scanf("%3s", kind) == 1) {
        if (kind[0] == 'L') {
            size_t n = 0;
            if (std::scanf("%zu", &n) != 1) return 1;
            spans.assign(n, {});
            for (auto& s : spans)
                if (std::scanf("%" SCNx64 " %" SCNx64 " %" SCNx64, &s.base, &s.layout_offset, &s.size) != 3) return 1;
        } else {
            uint64_t pc = 0, t = 0;
            if (std::scanf("%" SCNx64 " %" SCNx64, &pc, &t) != 2) return 1;
            std::printf("%" PRIx64 "\n", nxi::map_cross_file_target(spans.data(), spans.size(), pc, t));
        }
    }
    return 0;
}
