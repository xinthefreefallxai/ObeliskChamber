// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "own_mark_buffer.h"
#include "nxrt/own_particles.h"
#include <array>
#include <cmath>

namespace nxrt::own {
// Emitters share these values. Only the posed box and its two colours change between particles.
// light: from the game's units of light to those of the scene (own_sky.h, light_scale), for a glow that is an amount of light. One that is given as
// it is shown needs none. The game multiplies either once more on ground whose own glow counts in stops, because a mark cannot write that bit: such
// a mark gets dimmer in the dark and glares by day. Ours keeps what the mark itself asks for.
inline bool mark_inputs(GroundMark& row, const ParticleKind& kind, const std::array<uint32_t, 3>& textures, float light) {
    const auto& look = kind.look;
    const auto& mark = kind.mark;
    row.options = mark.bits;
    row.image = textures[0];
    row.bump = textures[1];
    row.height = textures[2];
    const bool normal = (mark.bits & ParticleMark::kNormalMap) != 0;
    const bool second = (look.pictures & 2u) && !normal;
    if (!row.image || ((normal || second) && !row.bump) || ((mark.bits & ParticleMark::kRelief) && !row.height)) return false;

    const float gain = ((mark.bits & ParticleMark::kGlowAsShown) ? std::exp2(mark.glow_strength) : mark.glow_strength * light) * 0.01f;
    if (!std::isfinite(gain)) return false;
    for (int j = 0; j < 3; ++j) row.glow[j] = mark.glow[j] * gain;
    row.glow[3] = mark.slope;
    row.normal = mark.normal;
    row.relief = mark.relief;
    row.pictures = (second ? 4u : 0u) | (look.more & ParticleLook::kSecondColor ? 8u : 0u);
    for (int i = 0; i < 2; ++i) {
        row.steps[i] = mark.relief_steps[i];
        row.colour_input[i] = static_cast<uint32_t>(look.color_input[i]);
        row.alpha_input[i] = static_cast<uint32_t>(look.alpha_input[i]);
        if (look.picture[i].flags & ParticlePicture::kSquare) row.pictures |= 1u << i;
    }
    row.join = static_cast<uint32_t>(look.color_from) | (static_cast<uint32_t>(look.alpha_from) << 8) |
               (static_cast<uint32_t>(look.color_mix[0]) << 16) | (static_cast<uint32_t>(look.alpha_mix[0]) << 24);
    row.mesh = static_cast<uint32_t>(look.color_mix[2]) | (static_cast<uint32_t>(look.alpha_mix[2]) << 8);
    return true;
}
} // namespace nxrt::own
