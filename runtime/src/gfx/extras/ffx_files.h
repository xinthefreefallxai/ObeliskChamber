// SPDX-License-Identifier: GPL-3.0-or-later
// Where the AMD FidelityFX DLLs are (FSR 3 upscaling and FSR 3 frame generation), and which one is missing when they are not. None of the
// DLLs is part of this repository; the release package carries AMD's signed builds (MIT) in upscalers\fsr\ next to the launcher.
//
//   upscaling          amd_fidelityfx_upscaler_vk.dll (FSR SDK v2.4.0, signedbin; FSR 3.1, or FSR 4 where AMD offers it), loaded through
//                      amd_fidelityfx_loader_vk.dll when that sits beside it; else amd_fidelityfx_vk.dll (FidelityFX SDK v1.1.4, FSR 3.1)
//   frame generation   amd_fidelityfx_vk.dll (FidelityFX SDK v1.1.4: the Vulkan frame-generation swapchain)
//
// Search, for each: the setting ([upscale] fsr_dll; for frame generation [dlss] frame_gen_dll, else fsr_dll: a folder, or a file in it),
// then upscalers\fsr\ next to the executable, next to the launcher (NXRT_LAUNCHER_DIR, set by the launcher), in the run folder, the older
// upscalers\fsr3\, the executable's folder. A setting whose folder lacks the files is logged and the default folders are searched after it.
//
// Linux: the only upscaler is the user-supplied fsr4-vk library (amd_fidelityfx_upscaler_vk.so: AMD's FSR 4.1.1 on Vulkan, GPL-3.0, exporting
// the ffx-api of SDK v1.1.4), which is only ever dlopen'ed. The same search runs over the same folders (upscalers/fsr/ next to the executable, the
// launcher's folder, the run folder, upscalers/fsr3/, the executable's folder) with '/' paths; there is no loader or v1.1.4 file there, and no
// frame generation (ffx_find_framegen finds nothing).
#pragma once

#include <string>

namespace nxrt::extras {

#ifdef _WIN32
using FfxPath = std::wstring;
#else
using FfxPath = std::string;   // UTF-8
#endif

struct FfxFind {
    FfxPath dll;            // the library to load; empty: not found
    std::string version;    // "v2.4.0" or "v1.1.4" (what the files are; Linux: "fsr4-vk"), empty when not found
    std::string missing;    // not found: the files missing and where they were looked for (one log line)
};

FfxFind ffx_find_upscaler();   // read once
FfxFind ffx_find_framegen();   // read once
std::string ffx_narrow(const FfxPath& w);

}  // namespace nxrt::extras
