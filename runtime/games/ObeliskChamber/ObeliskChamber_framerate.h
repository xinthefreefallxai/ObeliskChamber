// SPDX-License-Identifier: GPL-3.0-or-later
// The frame-rate choices shared by Recomp Options and F1.
#pragma once

#include <algorithm>
#include <cstdlib>
#include <iterator>

#include "nxrt/config.h"

namespace nxrt::games::ObeliskChamber {

inline constexpr int kFpsChoices[] = {-1, 0, 30, 60, 120};   // refresh rate, unlimited, numeric limits
inline constexpr const char* kTargetNames[] = {"Paused", "30 fps", "60 fps", "72 fps", "80 fps", "90 fps", "100 fps", "110 fps", "120 fps"};
inline constexpr const char* kTargetVals[] = {"0", "30", "60", "72", "80", "90", "100", "110", "120"};
static_assert(std::size(kTargetNames) == std::size(kTargetVals));

inline int saved_gameplay_fps() {
    if (config_get_bool("fefw", "fps240", false)) return 240;   // testing, never offered in the menus
    if (config_get_bool("fefw", "fps120", false)) return 120;
    return config_get_bool("fefw", "fps60", false) ? 60 : 30;
}

// The menu itself can run at 60 even with 120 selected for gameplay. Use the gameplay setting for the choices,
// and leave the saved target alone when a lower gameplay rate temporarily caps it.
inline int dynamic_target_count() {
    const int rate = saved_gameplay_fps();
    int count = 0;
    while (count < static_cast<int>(std::size(kTargetVals)) && std::atoi(kTargetVals[count]) <= rate) ++count;
    return count;
}
inline int dynamic_target_index() {
    const double target = std::min(config_get_double("nvn", "dynres_target", 0.0), static_cast<double>(saved_gameplay_fps()));
    for (int i = 0; i < static_cast<int>(std::size(kTargetVals)); ++i)
        if (target == std::atoi(kTargetVals[i])) return i;
    return -1;   // custom ini value
}

}  // namespace nxrt::games::ObeliskChamber
