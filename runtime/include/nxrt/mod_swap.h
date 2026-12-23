// SPDX-License-Identifier: GPL-3.0-or-later
// Mod swap: the functions a mod changes come from a small DLL that Set up builds when the mods change, instead of a new
// ObeliskChamber.exe (recomp/nxrecomp/delta.py picks and lifts them, game-build/release/fefw_build.py builds the DLL). At start, once
// the lifted modules are registered and before any guest code runs, the DLL's pointers to the exe's functions are filled and each
// replaced function gets a jump to its new copy (entry_patch.h). All of it or none: a half-applied mod would run some of its hooks and not
// others. Doing this at game start with only the changed functions is xc2-recomp's idea (PR 215, MIT; no code taken).
#pragma once
#include <cstdint>
#include <string>

#include "nxrt/abi.h"

// What the DLL exports as `nx_mod_swap`. recomp/nxrecomp/delta.py TABLE_TYPES writes the same declarations into the DLL's source; a change
// here needs a new kModSwapFormat, SWAP_FORMAT there.
struct NxSwapImport { uint64_t addr; void (**slot)(Ctx *); };
struct NxSwap {
    uint32_t size, format, abi;
    uint32_t exe_time, exe_size, exe_entry;
    uint32_t module_index;
    const FnEntry *fns; uint32_t nfns;
    const NxSwapImport *imports; uint32_t nimports;
    const NxResume *resume; uint32_t nresume;
};

namespace nxrt {

constexpr uint32_t kModSwapFormat = 1;

// The running exe as its PE header names it: a DLL is for one build of the exe only.
struct ExeStamp { uint32_t time, size, entry; };
ExeStamp exe_stamp();

// Checks `s` against this exe and its lifted modules and puts it in place. False with *why set: nothing was changed.
bool mod_swap_apply(const NxSwap& s, std::string* why);

// The DLL that <exe name>.swap next to the exe and mod_swap.txt in `exefs` (UTF-8), the folder of the game's code files, both name: loaded and
// applied. Set up writes both when the installed mods change code, and neither otherwise. False with *why set when the DLL can't be used, or when
// the two differ or one is missing: the game must not start then, its patched files need that code.
bool mod_swap_load(const std::string& exefs, std::string* why);

}  // namespace nxrt
