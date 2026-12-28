// SPDX-License-Identifier: GPL-3.0-or-later
// Ground marks are binned before the solid pass, so their animated size and turn
// are needed on the CPU. Keep the curve sampling in step with particle_life.glsl.
#pragma once
#include "mark_inputs.h"
#include "own_particle_way.h"

namespace nxrt::own {
namespace projected {
using Triple = std::array<float, 3>;

inline Triple value_at(const ParticleLook& l, unsigned n, const ParticleCurve& keys, float age, float life, float random) {
    const unsigned count = std::min(l.keys[n], 8u);
    if (!count) return {1, 1, 1};
    if (l.by_chance >> n & 1) {
        const auto& key = keys[std::min(static_cast<unsigned>(std::max(random, 0.0f) * static_cast<float>(count)), count - 1)];
        return {key[0], key[1], key[2]};
    }
    float t = age / std::max(life, 1e-6f);
    if (l.repeat[n] > 0) {
        t = age / l.repeat[n] + random * l.repeat_random[n];
        t -= std::floor(t);
    }
    unsigned i = 0;
    while (i + 1 < count && t > keys[i][3]) ++i;
    const auto& b = keys[i];
    if (!i || t >= b[3]) return {b[0], b[1], b[2]};
    const auto& a = keys[i - 1];
    const float h = (t - a[3]) / std::max(b[3] - a[3], 1e-6f);
    return {std::lerp(a[0], b[0], h), std::lerp(a[1], b[1], h), std::lerp(a[2], b[2], h)};
}

inline float pulse(ParticleWave wave, float t, float amount) {
    const float f = t - std::floor(t);
    float v = 0;
    if (wave == ParticleWave::Sine) v = std::cos(6.28318531f * t) * 0.5f + 0.5f;
    if (wave == ParticleWave::Saw) v = f;
    if (wave == ParticleWave::Square) v = f < 0.5f ? 1.0f : 0.0f;
    return std::abs(1.0f - v * amount);
}

// One matrix for all three edges. Its columns start at the particle's local axes.
inline void turn(const ParticleLook& l, const Particle& p, float age, Triple (&axis)[3]) {
    if (l.turn == ParticleTurn::None) return;
    const float drag = l.turn_drag;
    const float gone = drag == 1 ? age : drag == 0 ? float(age > 0) : (1 - std::pow(std::abs(drag), age)) / (1 - drag);
    const auto rotate = [&](unsigned i) {
        unsigned j = (i + 1) % 3, k = (i + 2) % 3;
        float a = p.random[i], b = p.random[j];
        const float side = (l.flags & (ParticleLook::kFlipTurnX << i)) && b > 0.5f ? -1.0f : 1.0f;
        const float angle = side * (p.turn[i] + gone * (l.turn_speed[i] + (a + b - 1) * l.turn_speed_random[i])) + (a - 0.5f) * l.turn_random[i];
        const float c = std::cos(angle), s = std::sin(angle);
        for (auto& v : axis) {
            const float x = v[j], y = v[k];
            v[j] = c * x - s * y;
            v[k] = s * x + c * y;
        }
    };
    switch (l.turn) {
    case ParticleTurn::X: rotate(0); break;
    case ParticleTurn::Y: rotate(1); break;
    case ParticleTurn::Z: rotate(2); break;
    case ParticleTurn::Yzx: rotate(1); rotate(2); rotate(0); break;
    case ParticleTurn::Xyz: rotate(0); rotate(1); rotate(2); break;
    case ParticleTurn::Zxy: rotate(2); rotate(0); rotate(1); break;
    default: break;
    }
}

inline bool pose(const ParticleKind& kind, const ParticleEmitter& e, const Particle& p, const ParticleAxes& axes,
                 const Way& way, const float* depth, GroundMark& row, MarkBox& box, float& ahead, const ParticleTint& tint = {1, 1, 1, 1}) {
    const float age = e.time - p.born;
    float at[3];
    if (!(age >= 0 && age < p.life && e.fade > 0) || !place_of(kind, e, p, p.axes == kNoAxes ? nullptr : &axes, way, at)) return false;
    const auto& l = kind.look;
    float place[3];
    for (unsigned i = 0; i < 3; ++i) {
        const float* m = &axes[4 * i];
        place[i] = m[0] * at[0] + m[1] * at[1] + m[2] * at[2] + m[3];
    }
    ahead = depth[0] * place[0] + depth[1] * place[1] + depth[2] * place[2] + depth[3];
    if (!std::isfinite(ahead)) return false;
    const auto within = [&](const float* range) {
        const auto span = range[1] - range[0];
        return std::clamp((ahead - range[0]) / (std::abs(span) > 1e-6f ? span : 1e-6f), 0.0f, 1.0f);
    };
    const float r = p.random[0];
    row.fade = e.fade;
    if (l.flags & ParticleLook::kNearFade) row.fade *= within(l.near_fade);
    if (l.flags & ParticleLook::kFarFade) row.fade *= 1 - within(l.far_fade);
    Triple scale = value_at(l, 4, l.size, age, p.life, r);
    if (l.flags & (ParticleLook::kWaveAlpha | ParticleLook::kWaveSize)) {
        const auto amount = pulse(l.wave, r * l.wave_random + (age + l.wave_phase) / std::max(l.wave_period, 1e-3f), l.wave_amount);
        if (l.flags & ParticleLook::kWaveAlpha) row.fade *= amount;
        if (l.flags & ParticleLook::kWaveSize) {
            const auto& h = l.wave_high;
            scale[0] *= amount;
            scale[1] *= pulse(l.wave, r * h[3] + (age + h[2]) / std::max(h[1], 1e-3f), h[0]);
            scale[2] *= amount;
        }
    }
    if (!(row.fade > 0 && std::isfinite(row.fade))) return false;
    // Translation uses the original columns. The scale is already included in e.size.
    Triple basis[3];
    for (unsigned i = 0; i < 3; ++i) {
        const float len = std::hypot(axes[i], axes[4+i], axes[8+i]);
        if (!(len > 1e-9f && len < 1e9f)) return false;
        for (unsigned j = 0; j < 3; ++j) basis[i][j] = axes[4*j+i] / len;
    }
    Triple local[3] = {{1,0,0}, {0,1,0}, {0,0,1}};
    turn(l, p, age, local);
    float span[3][3] = {};
    for (unsigned i = 0; i < 3; ++i) {
        const float size = p.size[i] * e.size[i] * scale[i];
        for (unsigned j = 0; j < 3; ++j)
            for (unsigned k = 0; k < 3; ++k) span[i][j] += size * local[i][k] * basis[k][j];
    }
    if (!box.set(row, place, span, l.centre)) return false;
    for (unsigned i = 0; i < 2; ++i) {
        float* color = i ? row.second : row.colour;
        const auto rgb = value_at(l, i, l.color[i], age, p.life, r);
        for (unsigned j = 0; j < 3; ++j) color[j] = e.color[i][j] * l.color_scale * rgb[j];
        color[3] = e.color[i][3] * value_at(l, 2 + i, l.alpha[i], age, p.life, r)[0];
        for (unsigned j = 0; j < 4 && !i; ++j) color[j] *= tint[j];
        for (unsigned j = 0; j < 4; ++j) if (!std::isfinite(color[j])) return false;
    }
    // Only reject zeros independent of the texture. For threshold alpha, a zero
    // threshold can give full coverage, so keep that case.
    const float a = row.colour[3], b = row.second[3];
    switch (l.alpha_from) {
    case ParticleAlpha::First: return a != 0;
    case ParticleAlpha::Both: return a != 0 && b != 0;
    case ParticleAlpha::Sum: return true;
    default: return b != 0;
    }
}
} // namespace projected
} // namespace nxrt::own
