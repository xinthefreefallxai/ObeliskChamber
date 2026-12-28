// SPDX-License-Identifier: GPL-3.0-or-later
// [gfx] own_renderer: the primaries our picture's light is reckoned in. The game brings the colours of surfaces, people, glow and effects into its
// working primaries (BT.2020 in most display modes) before it lights them, while its sun, lamps and cube maps are in them already. So does ours.
#pragma once

#include <array>
#include <cstddef>

#include "nxrt/own_effects.h"

namespace nxrt::own {

using ColorMatrix = std::array<float, 9>;   // rows

inline constexpr ColorMatrix kNoChange = {1, 0, 0, 0, 1, 0, 0, 0, 1};
inline constexpr ColorMatrix kBt709ToBt2020 = {0.6274039f, 0.3292830f, 0.0433131f, 0.0690973f, 0.9195404f, 0.0113623f, 0.0163914f, 0.0880133f, 0.8955953f};
inline constexpr ColorMatrix kP3ToBt2020 = {0.7538330f, 0.1985974f, 0.0475696f, 0.0457438f, 0.9417772f, 0.0124789f, -0.0012103f, 0.0176017f, 0.9836086f};

// What a stored colour (a texture, a dye, a glow) goes through before it is lit. Once only.
inline const ColorMatrix& to_working(const ToneCurve& tone) {
    return !tone.wide ? kNoChange : tone.p3 ? kP3ToBt2020 : kBt709ToBt2020;
}
inline std::array<float, 3> turned(const ColorMatrix& m, const std::array<float, 3>& c) {
    std::array<float, 3> out;
    for (size_t i = 0; i < 3; ++i) out[i] = m[3 * i] * c[0] + m[3 * i + 1] * c[1] + m[3 * i + 2] * c[2];
    return out;
}

}  // namespace nxrt::own
