// SPDX-License-Identifier: GPL-3.0-or-later
// Jumps from lifted functions to their replacements (include/nxrt/entry_patch.h): each function's first 5 bytes become `jmp rel32` to a
// 14-byte `jmp [rip+0]; .quad target` in one block within 2 GiB of all of them (the replacements' DLL can load anywhere).
#include "nxrt/entry_patch.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "nxrt/os/vm.h"

namespace nxrt {
namespace {

constexpr size_t kFarJump = 16;                 // FF 25 00000000 + 8-byte target, padded
constexpr uint64_t kReach = 0x7FFF0000;         // what a rel32 reaches, with room for the instruction's own length

// Memory within reach of every address in [lo, hi]: the free region nearest to them.
uint8_t* alloc_near(uint64_t lo, uint64_t hi, size_t size) {
    if (hi - lo >= kReach) return nullptr;
    const uint64_t gran = std::max<uint64_t>(os::alloc_granularity(), 0x10000);
    const uint64_t first = hi > kReach ? hi - kReach + gran : gran, last = lo + kReach - size - gran;
    for (uint64_t step = 0; step < kReach; step += gran) {
        for (const uint64_t want : {hi + step, lo - step}) {
            const uint64_t at = want & ~(gran - 1);
            if (at < first || at > last) continue;      // also what wraps around 0
            void* const p = os::vm_reserve(at, size);     // fails where anything is mapped
            if (!p) continue;
            if (os::vm_commit(p, size, os::Prot::RW)) return static_cast<uint8_t*>(p);
            os::vm_release(p, size);
        }
    }
    return nullptr;
}

bool write_code(void* at, const void* bytes, size_t n) {
    // whole pages: mprotect takes nothing less, and VirtualProtect rounds to them itself
    const uint64_t page = os::page_size(), first = reinterpret_cast<uint64_t>(at) & ~(page - 1);
    const size_t len = static_cast<size_t>(((reinterpret_cast<uint64_t>(at) + n + page - 1) & ~(page - 1)) - first);
    void* const pages = reinterpret_cast<void*>(first);
    os::Prot old = os::Prot::RX;
    if (!os::vm_protect(pages, len, os::Prot::RWX, &old)) return false;
    std::memcpy(at, bytes, n);
    os::vm_protect(pages, len, old);
    os::vm_flush_code(at, n);
    return true;
}

}  // namespace

bool entry_jumps_write(const std::vector<EntryJump>& jumps, std::string* why) {
    if (jumps.empty()) return true;
    char line[128];
    uint64_t lo = ~uint64_t(0), hi = 0;
    for (const EntryJump& j : jumps) {
        lo = std::min(lo, reinterpret_cast<uint64_t>(j.from));
        hi = std::max(hi, reinterpret_cast<uint64_t>(j.from));
    }
    const size_t size = jumps.size() * kFarJump;
    uint8_t* const far_jumps = alloc_near(lo, hi, size);
    if (!far_jumps) {
        *why = "no free memory near the program for the jumps";
        return false;
    }
    for (size_t i = 0; i < jumps.size(); i++) {
        uint8_t* f = far_jumps + i * kFarJump;
        const uint8_t head[6] = {0xFF, 0x25, 0, 0, 0, 0};
        std::memcpy(f, head, sizeof head);
        std::memcpy(f + 6, &jumps[i].to, 8);
    }
    if (!os::vm_protect(far_jumps, size, os::Prot::RX)) {
        std::snprintf(line, sizeof line, "memory for the jumps can't be made executable (error %u)", os::vm_last_error());
        *why = line;
        os::vm_release(far_jumps, size);
        return false;
    }
    os::vm_flush_code(far_jumps, size);

    std::vector<uint8_t> saved(jumps.size() * kEntryJumpBytes);
    for (size_t i = 0; i < jumps.size(); i++) {
        std::memcpy(&saved[i * kEntryJumpBytes], jumps[i].from, kEntryJumpBytes);
        uint8_t jmp[kEntryJumpBytes] = {0xE9};
        const int32_t rel = static_cast<int32_t>(reinterpret_cast<int64_t>(far_jumps + i * kFarJump) -
                                                 (reinterpret_cast<int64_t>(jumps[i].from) + static_cast<int64_t>(kEntryJumpBytes)));
        std::memcpy(jmp + 1, &rel, 4);
        if (write_code(jumps[i].from, jmp, sizeof jmp)) continue;
        std::snprintf(line, sizeof line, "the program's code can't be changed (error %u)", os::vm_last_error());
        *why = line;
        bool back = true;
        while (i--) back = write_code(jumps[i].from, &saved[i * kEntryJumpBytes], kEntryJumpBytes) && back;
        if (back) os::vm_release(far_jumps, size);
        return false;
    }
    return true;
}

}  // namespace nxrt
