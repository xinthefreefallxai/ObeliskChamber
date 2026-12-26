// SPDX-License-Identifier: GPL-3.0-or-later
// The addresses of main that fefw_hle.cpp uses, and the build ID itself (fefw_stub.cpp), for each supported build of main (recomp/games/fefw/config.py BUILDS). The build is chosen
// when fefw_hle.cpp is compiled, with the build the lifted libraries come from: FEFW_BUILD_<main's build ID> (Set up:
// game-build/release/fefw_build.py; the developer build: game-build/fefw/CMakeLists.txt). Absolute guest addresses (main at 0x7100000000).
// The 1.2.0 values were found by matching the two builds' functions and the code that references each global.
#pragma once

#include <stdint.h>

namespace fefw_build {

#if defined(FEFW_BUILD_DB93B0125F4850601D61C3EDDE012F8EB2ECFE77)   // update 131072
constexpr const char kMainBuild[] = "DB93B0125F4850601D61C3EDDE012F8EB2ECFE77";   // the build itself (fefw_stub.cpp: FefwRtModules main_build)
constexpr uint64_t kCullTypeKey = 0x710223e038ull;
constexpr uint64_t kCullTypeGuard = 0x710223e048ull;
constexpr uint64_t kCullPartsMin = 0x71021a7538ull;
constexpr uint64_t kPickParts = 0x7101977f90ull;
constexpr uint64_t kZeroFill = 0x7101a43dd0ull;
constexpr uint64_t kObjUpdateCommon = 0x7100a9da20ull;
constexpr uint64_t kObjUpdateB = 0x7100a9e1e0ull;
constexpr uint64_t kObjQueueRemoval = 0x7100a9a4e0ull;
constexpr uint64_t kRemovalLock = 0x71021a7560ull;
constexpr uint64_t kLock = 0x7101a41ed0ull;
constexpr uint64_t kUnlock = 0x7101a41ee0ull;
constexpr uint64_t kLodModels = 0x71021703f0ull;
constexpr uint64_t kG3dCosTable = 0x710216a1c8ull;
constexpr uint64_t kG3dSinTable = 0x710216a1d0ull;
constexpr uint64_t kJobContextRef = 0x7102170440ull;
constexpr uint64_t kWaveSoundVtable = 0x7101fbced8ull;
constexpr uint64_t kSequenceSoundVtable = 0x7101fbc3f0ull;
constexpr uint64_t kStreamSoundVtable = 0x7101fbc848ull;
constexpr uint64_t kSound3DManagerAmbientUpdate = 0x7100277f50ull;
#elif defined(FEFW_BUILD_BDE67CF40E0FE77113188F3AA9D01DD545C6B536)   // update 1.2.0
constexpr const char kMainBuild[] = "BDE67CF40E0FE77113188F3AA9D01DD545C6B536";
constexpr uint64_t kCullTypeKey = 0x710227e170ull;
constexpr uint64_t kCullTypeGuard = 0x710227e180ull;
constexpr uint64_t kCullPartsMin = 0x71021e7538ull;
constexpr uint64_t kPickParts = 0x71019a7890ull;
constexpr uint64_t kZeroFill = 0x7101a74640ull;
constexpr uint64_t kObjUpdateCommon = 0x7100aa3a00ull;
constexpr uint64_t kObjUpdateB = 0x7100aa41c0ull;
constexpr uint64_t kObjQueueRemoval = 0x7100aa04c0ull;
constexpr uint64_t kRemovalLock = 0x71021e7560ull;
constexpr uint64_t kLock = 0x7101a72740ull;
constexpr uint64_t kUnlock = 0x7101a72750ull;
constexpr uint64_t kLodModels = 0x71021b61a8ull;
constexpr uint64_t kG3dCosTable = 0x71021afef0ull;
constexpr uint64_t kG3dSinTable = 0x71021afef8ull;
constexpr uint64_t kJobContextRef = 0x71021b61f8ull;
constexpr uint64_t kWaveSoundVtable = 0x7101ffbed8ull;
constexpr uint64_t kSequenceSoundVtable = 0x7101ffb3f0ull;
constexpr uint64_t kStreamSoundVtable = 0x7101ffb848ull;
constexpr uint64_t kSound3DManagerAmbientUpdate = 0x7100277f50ull;
#else
#error "fefw_hle.cpp: define FEFW_BUILD_<main's build ID> for a build in recomp/games/fefw/config.py BUILDS"
#endif

}  // namespace fefw_build
