// SPDX-License-Identifier: GPL-3.0-or-later
// [gfx] own_uncalled_guard: a lookup of the game that reads through a broken entry of its table answers "not there" instead of ending the game.
//
// The game keeps the names of a material's parameters in a hash table of its shader, and looks them up for every figure in every frame. Once, with
// [gfx] own_renderer_uncalled on, an entry of such a table held something that was no address, and the game crashed in the lookup. Who wrote it is not known, nor
// whether it was written at all. Here the fault itself is answered, so there is no cost while nothing is wrong.
//
// The entry is put back, whichever of the game's functions has read it, and in every table of this kind, whatever it is for (the game's library has one kind).
// When the rest of the table is whole, it says what the entry has to hold: the entry and the register that the broken value is in get it, and the function goes on
// as if nothing had been. This needs all of it: a value above 4 GiB that cannot be read, one table that a register leads to and that has this value in one entry,
// one unbroken chain of names, and every other entry as the chain says. A second thread that has read the entry before it was put back gets the right value too.
//
// In the lookup itself more is known. When the whole table is right and it still has a value that cannot be read, it has read wrongly, and begins its search again.
// And when nothing can be put back, it returns the way it does for a name that the table does not have, which each of its callers deals with. What was to be set then
// is not: a fade or a colour of that material can stay wrong until the game changes it again or makes the material anew. This holds for nothing of the lookup
// before it has made its frame and hashed the name, after which it only reads, and not for what it calls.
//
// Every other fault goes to the crash report, also one of our own code.
#pragma once
#include <array>
#include <cstdint>
#include <string>

#include "nxrt/abi.h"

namespace nxrt::games::ObeliskChamber::own_guard {

// The lookup: a lifted function f(x0: the table, x1: the name) that returns a node in x0, or 0. It lowers sp by `frame`, keeps x29 and x30 at the new sp,
// x25 at 16 from it and x24 down to x19 from 32 on, and sets x29 to it. All its reads of the table's entries come after its call of the hash, and from there on
// it writes to no memory of the guest; `after`: the places it returns to from that call and from the comparisons of two names. x30 holds one of them from then
// on, and only then the guest's registers are known to be written back.
struct Lookup {
    GuestFn host = nullptr;
    uint64_t frame = 0;
    std::array<uint64_t, 3> after{};           // the first: from the hash
};

bool install(const Lookup& lookup);            // from now on, on every thread. False: no lookup, or no handler
// The game's own, from the table of its version, when own_renderer_uncalled and own_uncalled_guard are on. Asked for at the start of each of the game's render
// graphs: when our hooks are put in, the game's functions are not registered yet. Once they are, it is there (true), or there is one line and no more tries.
bool install_for_game();
void remove();
uint64_t answered();                           // how many faults were answered since the start, in both ways

}  // namespace nxrt::games::ObeliskChamber::own_guard
