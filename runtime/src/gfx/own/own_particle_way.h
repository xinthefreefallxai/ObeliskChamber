// SPDX-License-Identifier: GPL-3.0-or-later
// Our own renderer: where a particle is by the formula of its emitter, and how far its shape can reach (nxrt/own_particles.h). For all that show
// particles: how they look at their age is in shaders/particle_life.glsl.
#pragma once
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>

#include "nxrt/own_particles.h"

namespace nxrt::own {

inline constexpr uint32_t kEmitterIndex = 0x1fffffffu;

// Sorts the emitters: by pass, then those that are seen through walls first, then the sets by priority and distance, then as they are listed.
inline void particle_order(const Particles& all, const std::vector<ParticleEmitter>& list, const float* clip, std::vector<uint64_t>& order) {
    order.clear();
    for (uint32_t i = 0; i < list.size(); ++i) {
        const ParticleEmitter& e = list[i];
        const float origin[3] = {e.axes[3], e.axes[7], e.axes[11]};
        const ParticleSet* set = e.set < all.sets.size() ? &all.sets[e.set] : nullptr;
        const float* at = set ? set->place : origin;
        const float distance = clip[12] * at[0] + clip[13] * at[1] + clip[14] * at[2] + clip[15];
        const uint32_t nearness = e.on_screen ? 0xffffff : ~std::bit_cast<uint32_t>(distance > 0 ? distance : 0.0f) >> 8,
                       priority = e.on_screen ? 255u : 255u - (set ? set->priority : ParticleSet{}.priority);
        const bool walls = e.kind < all.kinds.size() && all.kinds[e.kind] && all.kinds[e.kind]->look.more & ParticleLook::kThroughWalls;
        order.push_back(uint64_t{static_cast<uint32_t>(e.pass) & 3} << 62 | uint64_t{!walls} << 61 | uint64_t{priority} << 53 | uint64_t{nearness & 0xffffff} << 29 | (i & kEmitterIndex));
    }
    std::sort(order.begin(), order.end());
}

// How far a particle has gone a time after its birth: that many times its speed, and that many times what pulls it. `keeps` is the part of its
// speed that it keeps in a unit of time. At 1 nothing slows it. At 0 it goes once by its speed and stays there. Below 0 the game's formula gives no number,
// so that nothing is seen of it, and nor does this one.
struct Went {
    float along, down;
};
class Way {
public:
    explicit Way(float keeps) : free_(keeps == 1), stops_(keeps == 0), fall_(free_ || stops_ ? 0.0f : std::log(keeps)), part_(free_ ? 0.0f : 1 / (1 - keeps)) {}
    Went after(float t) const {
        if (free_) return {t, t * t / 2};
        const float left = stops_ ? (t > 0 ? 0.0f : 1.0f) : std::exp(fall_ * t);
        return {(1 - left) * part_, (stops_ ? t : t - (left - 1) / fall_) * part_};
    }

private:
    bool free_, stops_;
    float fall_, part_;
};

// What pulls a particle of a kind that moves, along the axes that its place is along. own: the axes it was born with, none: it goes with its emitter.
// The world's pull keeps its strength however those are stretched, but its way is stretched with all the rest of the particle's.
inline std::array<float, 3> pull_of(const ParticleKind& k, const ParticleEmitter& e, const ParticleAxes* own) {
    if (!k.world_pull) return {k.pull[0], k.pull[1], k.pull[2]};
    if (!own) return {e.pull[0], e.pull[1], e.pull[2]};
    std::array<float, 3> out;
    for (int i = 0; i < 3; ++i) {
        const float x = (*own)[i], y = (*own)[4 + i], z = (*own)[8 + i], longest = std::sqrt(x * x + y * y + z * z);
        out[i] = longest > 0 ? (x * k.pull[0] + y * k.pull[1] + z * k.pull[2]) / longest : 0.0f;   // a flat one is not pulled that way
    }
    return out;
}

// The place of one of an emitter's particles now, along the axes that it has. Not of a kind with forces: those are moved step by step.
// own: see pull_of. False: it is no number, or too far away to be one of a place. The game shows nothing there either.
inline bool place_of(const ParticleKind& k, const ParticleEmitter& e, const Particle& p, const ParticleAxes* own, const Way& way, float (&out)[3]) {
    const Went gone = k.moves ? way.after(e.time - p.born + e.step) : Went{0, 0};
    const auto pull = pull_of(k, e, own);
    float sum = 0;
    for (int i = 0; i < 3; ++i) {
        out[i] = p.place[i] + (p.velocity[i] * gone.along + pull[i] * gone.down) * p.momentum;
        sum += std::abs(out[i]);
    }
    return sum < 1e12f;
}

// The farthest that the shape can reach from its middle at any age, for a particle of size 1. mesh: none for a square. Textures do not count.
inline float reach_of(const ParticleLook& look, const ParticleEmitter& e, const ParticleMesh* mesh) {
    float most = 0;
    const uint32_t keys = std::min(look.keys[4], 8u);
    for (uint32_t i = 0; i < keys; ++i) most = std::max({most, std::abs(look.size[i][0]), std::abs(look.size[i][1]), std::abs(look.size[i][2])});
    if (!keys) most = 1;
    if (look.flags & ParticleLook::kWaveSize) most *= 1 + std::max(std::abs(look.wave_amount), std::abs(look.wave_high[0]));
    const auto& cut = look.cut;                            // a cut can also lie outside the plain square
    const float corner = std::max(0.7072f, 1.0001f * std::hypot(std::max(std::abs(cut[0]), std::abs(cut[2])), std::max(std::abs(cut[1]), std::abs(cut[3]))));
    const float shape = (mesh ? mesh->radius : corner) + 0.5f * std::hypot(look.centre[0], look.centre[1]);
    return most * (std::max({std::abs(e.size[0]), std::abs(e.size[1]), std::abs(e.size[2])}) * shape);
}

// Where the next vertices go behind some in the same buffer that a frame in flight may still read. On memory that has to be flushed, that writes whole atoms:
// none may hold both. No GPU has larger ones than this.
constexpr uint64_t kLargestAtom = 256;
constexpr uint32_t after_those_read(uint32_t vertices, uint64_t size) {
    return static_cast<uint32_t>(((vertices * size + kLargestAtom - 1) / kLargestAtom * kLargestAtom + size - 1) / size);
}

}  // namespace nxrt::own
