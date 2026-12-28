// SPDX-License-Identifier: GPL-3.0-or-later
// Our own renderer: moves the particles whose way no formula gives (nxrt/own_particles.h, ParticleMove).
#pragma once
#include "nxrt/own_particles.h"

namespace nxrt::own {

// Brings the particles of all ParticleMoves to where they are in this frame, once however often it is asked. The renderer's thread only.
void move_particles(const Particles& all);

}  // namespace nxrt::own
