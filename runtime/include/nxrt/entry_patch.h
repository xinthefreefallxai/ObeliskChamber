// SPDX-License-Identifier: GPL-3.0-or-later
// Jumps from lifted functions to their replacements (mod_swap.h): the first 5 bytes of each function are overwritten with a jump, once,
// before any guest thread runs, so no call pays for a check afterwards and the exe needs nothing prepared in it. The original never
// runs again. Overwriting the start of a compiled function is what N64: Recompiled's mod loader does (N64ModernRuntime, idea only);
// the jump goes through a 14-byte absolute one within 2 GiB of the exe, as hook libraries such as MinHook place theirs (idea only).
#pragma once
#include <cstddef>
#include <string>
#include <vector>

namespace nxrt {

struct EntryJump {
    void* from;       // a compiled function's start: at least kEntryJumpBytes of it are its own
    const void* to;
};
constexpr size_t kEntryJumpBytes = 5;

// Writes every jump, or none: when one can't be written the ones before it are taken back, *why says what failed and the result is
// false. Not thread safe, and no thread may be running the functions: call it before guest threads start.
bool entry_jumps_write(const std::vector<EntryJump>& jumps, std::string* why);

}  // namespace nxrt
