// SPDX-License-Identifier: GPL-3.0-or-later
// A copy of the guest's memory in a file, for work on code that reads the game's structures: a tool maps it at the same addresses and runs
// that code without the game. The file holds the game's own data: it stays on the PC that made it.
#pragma once
#include <cstdint>
#include <string>

namespace nxrt::snapshot {

struct Registers {
    uint64_t x[32] = {};                  // x[31] is SP
    uint64_t pc = 0;                      // where it was taken
};

// Writes everything committed in the guest's address space. The other threads go on, so what they write meanwhile may be torn. Takes some
// seconds, and as much disk space as the game uses memory (empty pages take none).
bool write(const std::string& file, const Registers& regs, std::string* err);

// Maps a file at the original addresses, read only. Pages are read from the disk when they are touched. For a process without a guest.
bool map(const std::string& file, Registers* regs, std::string* err);

}  // namespace nxrt::snapshot
