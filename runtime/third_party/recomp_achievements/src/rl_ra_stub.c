/* SPDX-License-Identifier: GPL-3.0-or-later
 * ObeliskChamber's own file, not part of Recomp Achievements: rl_achievements.c calls these two hooks of its RetroAchievements part
 * (rl_ra.c), which this copy leaves out. rl_ra.c itself defines them as empty functions when built without RL_ACH_WITH_RA. */
#include "rl_internal.h"

void rl__ra_frame(void) {}
void rl__ra_shutdown(void) {}
