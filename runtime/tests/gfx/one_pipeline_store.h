// SPDX-License-Identifier: GPL-3.0-or-later
// The renderers of a test program, hundreds one after another, compile each pipeline once.
// NVIDIA's store on disk is one file for each process of a program that runs at the time, and each new device takes the first one that is free. Beside
// others of the same program a renderer can get a file without its shaders, and compile all of them for seconds: a group took 5 to 9 times as long.
#pragma once
#include <vector>

#include "own/own_pipelines.h"

namespace gfxtest {
inline std::vector<char> g_pipeline_store;
inline const bool g_one_pipeline_store = (nxrt::own::pipelines_between_devices_for_test = &g_pipeline_store, true);
}  // namespace gfxtest
