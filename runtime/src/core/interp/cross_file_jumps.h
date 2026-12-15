// SPDX-License-Identifier: GPL-3.0-or-later
// Eden's back-to-back module layout for the guest interpreter's PC-relative targets ([mods] cross_file_jumps): the runtime's copy of
// recomp/nxrecomp/program.py Env.pcrel and game-build/release/fefw_build.py map_cross_file_target. runtime/tests/interp/cross_file_jumps_check.py
// feeds the same layouts and addresses to this function and to both Python ones and compares the results.
#pragma once

#include <cstddef>
#include <cstdint>

namespace nxi {

// One module: its base here, its offset in Eden's layout (the sum of the image sizes of the modules loaded before it) and its image
// size (data's end + .bss, page-aligned).
struct CodeFileSpan {
    uint64_t base, layout_offset, size;
};

// The target of the PC-relative instruction at pc, mapped onto our module bases when it leaves pc's module and lands inside
// another module in Eden's layout; otherwise (pc in no module, the target in pc's own module or outside every module in Eden's
// layout) the target as it is. Unsigned wraparound is intended: offsets compare as the lifter's Python ints do for in-range values.
inline uint64_t map_cross_file_target(const CodeFileSpan* spans, size_t n, uint64_t pc, uint64_t target) {
    const CodeFileSpan* me = nullptr;
    for (size_t i = 0; i < n; i++)
        if (pc - spans[i].base < spans[i].size) me = &spans[i];
    if (!me || target - me->base < me->size) return target;
    const uint64_t t = me->layout_offset + (target - me->base);
    for (size_t i = 0; i < n; i++)
        if (t - spans[i].layout_offset < spans[i].size) return spans[i].base + (t - spans[i].layout_offset);
    return target;
}

}  // namespace nxi
