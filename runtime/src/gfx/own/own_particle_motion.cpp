// SPDX-License-Identifier: GPL-3.0-or-later
// Moves particles step by step (own_particle_motion.h). The game does this on the GPU, one dispatch for each emitter. Here it is on the CPU: what
// comes next, which are in the picture and in what order, needs the places there too. A scene has a few thousand of them at most, some 20 ns each. When
// there are more, other threads help.
//
// A frame that was not drawn, an emitter that nobody saw for a while: the emitter's clock has gone on, and the steps that are missing are done one
// after the other. What a frame took over cannot be lost: the reader gives a birth again until it is here.
#include "own_particle_motion.h"

#include <windows.h>

#include <emmintrin.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <numbers>
#include <optional>

#include "nxrt/cpu_limit.h"

namespace nxrt::own {
namespace {
constexpr float kPi = std::numbers::pi_v<float>;
constexpr float kAsGood = 0.05f;          // times closer than that are the same: a clock that has run for long has no finer ones
constexpr int kMostMissed = 64;           // steps done for what was missed, of 1 or longer
constexpr size_t kShare = 2048;           // particles that are worth another thread's while
constexpr uint32_t kMostThreads = 8;

// Calls work(0) to work(count - 1), each once and in any order, on this thread and up to `helpers` of Windows' pool.
template<class F> void shared_out(size_t count, uint32_t helpers, const F& work) {
    struct Job {
        const F& work;
        const size_t count;
        std::atomic<size_t> next{0};
        void run() {
            for (size_t i; (i = next.fetch_add(1, std::memory_order_relaxed)) < count;) work(i);
        }
    } job{work, count};
    TP_WORK* const others = helpers && count > 1 ? CreateThreadpoolWork([](PTP_CALLBACK_INSTANCE, void* j, PTP_WORK) { static_cast<Job*>(j)->run(); }, &job, nullptr) : nullptr;
    for (uint32_t i = 0; others && i < helpers; ++i) SubmitThreadpoolWork(others);
    job.run();
    if (!others) return;
    WaitForThreadpoolWorkCallbacks(others, TRUE);   // those that have not begun never do
    CloseThreadpoolWork(others);
}
uint32_t helpers_for(size_t particles) {
    static const uint32_t most = std::clamp(host_threads() / 2, 1u, kMostThreads) - 1;
    return static_cast<uint32_t>(std::min<size_t>(particles / kShare, most));
}

struct V3 { float x, y, z; };
V3 operator+(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
V3 operator-(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
V3 operator*(V3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
float dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
V3 cross(V3 a, V3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
V3 v3(const float* p) { return {p[0], p[1], p[2]}; }

V3 row(const ParticleAxes& m, int i) { return v3(m.data() + 4 * i); }
V3 origin(const ParticleAxes& m) { return {m[3], m[7], m[11]}; }
V3 turned(const ParticleAxes& m, V3 v) { return {dot(row(m, 0), v), dot(row(m, 1), v), dot(row(m, 2), v)}; }
V3 turned_back(const ParticleAxes& m, V3 v) { return row(m, 0) * v.x + row(m, 1) * v.y + row(m, 2) * v.z; }   // where it does not scale
V3 undone(const ParticleAxes& m, V3 v) {  // also where it does. 0 for one that is flat
    const V3 x = cross(row(m, 1), row(m, 2)), y = cross(row(m, 2), row(m, 0)), z = cross(row(m, 0), row(m, 1));
    const float size = dot(row(m, 0), x);
    return std::abs(size) > 1e-30f ? (x * v.x + y * v.y + z * v.z) * (1 / size) : V3{};
}
V3 turned_back_unit(const ParticleAxes& m, V3 v) {   // as if each of its axes had the length 1
    const V3 to = turned_back(m, v);
    const auto by = [&](int i) {
        const float size = std::sqrt(m[i] * m[i] + m[4 + i] * m[4 + i] + m[8 + i] * m[8 + i]);
        return size > 0 ? 1 / size : 0.0f;
    };
    return {to.x * by(0), to.y * by(1), to.z * by(2)};
}

// The cosine of whole turns.
__m128 cosine(__m128 turns) {
    turns = _mm_sub_ps(turns, _mm_cvtepi32_ps(_mm_cvtps_epi32(turns)));   // -0.5 to 0.5
    const __m128 a = _mm_sub_ps(_mm_set1_ps(0.25f), _mm_andnot_ps(_mm_set1_ps(-0.0f), turns)), x = _mm_mul_ps(a, _mm_set1_ps(2 * kPi)), s = _mm_mul_ps(x, x);   // the sine of x
    __m128 y = _mm_set1_ps(-2.5052108e-8f);
    for (const float k : {2.7557319e-6f, -1.9841270e-4f, 8.3333333e-3f, -1.6666667e-1f, 1.0f}) y = _mm_add_ps(_mm_mul_ps(y, s), _mm_set1_ps(k));
    return _mm_mul_ps(y, x);
}

// Waves over a way of the same length for all particles: the sum of sin(b) - sin(a) for each.
struct Waves {
    float rate[4], part[4];
    Waves() = default;
    Waves(const ParticleForces& f, float way) {
        for (int i = 0; i < 4; ++i) {
            const float length = f.sway.period * f.sway.length[i];
            rate[i] = length != 0 ? 1 / length : 0.0f;
            part[i] = 2 * f.sway.part[i] * std::sin(kPi * way * rate[i]);
        }
    }
    __m128 at(__m128 middle) const {      // of the way
        __m128 sum = _mm_setzero_ps();
        for (int i = 0; i < 4; ++i) sum = _mm_add_ps(sum, _mm_mul_ps(cosine(_mm_mul_ps(middle, _mm_set1_ps(rate[i]))), _mm_set1_ps(part[i])));
        return sum;
    }
};

// Speeds in the table around a place, which repeats after 32 along x and y and is mirrored along z.
V3 swirl_at(const uint32_t* table, V3 at) {
    const __m128 p = _mm_min_ps(_mm_add_ps(_mm_setr_ps(std::abs(at.x), std::abs(at.y), std::abs(at.z), 0), _mm_set1_ps(0.5f)), _mm_set1_ps(1e9f));
    const __m128i above = _mm_cvttps_epi32(p);   // the entry after it: the middle of the first one is at 0.5
    float part[4];
    int32_t next[4];
    _mm_storeu_ps(part, _mm_sub_ps(p, _mm_cvtepi32_ps(above)));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(next), above);
    const int32_t x = next[0] - 1, y = next[1] - 1, z = next[2] - 1;
    const __m128i none = _mm_setzero_si128();
    const auto entry = [&](int i, int j, int k) {
        const int at_z = (z + k) & 63;
        const uint32_t v = table[((at_z > 31 ? 63 - at_z : at_z) * 32 + ((y + j) & 31)) * 32 + ((x + i) & 31)];
        return _mm_cvtepi32_ps(_mm_unpacklo_epi16(_mm_unpacklo_epi8(_mm_cvtsi32_si128(static_cast<int>(v)), none), none));
    };
    const auto mix = [](__m128 a, __m128 b, __m128 t) { return _mm_add_ps(a, _mm_mul_ps(_mm_sub_ps(b, a), t)); };
    const __m128 tx = _mm_set1_ps(part[0]), ty = _mm_set1_ps(part[1]), tz = _mm_set1_ps(part[2]);
    const auto layer = [&](int k) { return mix(mix(entry(0, 0, k), entry(1, 0, k), tx), mix(entry(0, 1, k), entry(1, 1, k), tx), ty); };
    float to[4];
    _mm_storeu_ps(to, _mm_sub_ps(_mm_mul_ps(mix(layer(0), layer(1), tz), _mm_set1_ps(1.0f / 255)), _mm_set1_ps(0.5f)));
    return v3(to);
}

// An emitter's particles over one length of time.
class Step {
public:
    Step(const ParticleKind& kind, const ParticleForces& forces, const ParticleAxes& emitter, const ParticleAxes& turn, float dt)
        : f_(forces), emitter_(emitter), pull_(v3(kind.pull)), dt_(dt), keeps_(kind.drag != 0 ? std::pow(std::abs(kind.drag), dt) : 0.0f) {
        if (f_.which & f_.kSway) {
            const float rise = f_.sway.together ? dt * f_.sway.period * 0.01f * f_.sway.speed : 0.0f;
            waves_ = Waves(f_, dt + rise);
            if (rise != 0) start_ = Waves(f_, -rise);
            rise_ = rise;
        }
        if (f_.world_pull && f_.follow == ParticleForces::Follow::Emitter) pull_ = turned_back(turn, pull_);
    }
    // time: at its start. birth: the axes from the particle's birth, for those that have them.
    void operator()(Particle& p, float* way, const ParticleAxes* birth, float time) const {
        using Follow = ParticleForces::Follow;
        const float age = time - p.born, m = p.momentum * dt_;
        const V3 was = v3(p.place);
        const ParticleAxes& own = birth ? *birth : emitter_;
        V3 at = was + v3(p.velocity) * dt_;
        if (f_.which & f_.kSway) at = at + sway(p, age, time);
        if (f_.which & f_.kDrift) {
            const V3 drift = v3(f_.drift.way);   // the emitter's size counts, as in the game
            at = at + (!f_.drift.world ? drift : birth ? turned_back_unit(own, drift) : turned_back(own, drift)) * m;
        }
        V3 speed = v3(p.velocity) * keeps_ + (f_.world_pull && birth ? turned_back_unit(own, pull_) : pull_) * dt_;
        if (f_.which & f_.kKicks && f_.kicks.every && static_cast<int64_t>(age) % f_.kicks.every == 0) {
            // The sine of whole turns is the cosine a quarter later. Half a turn is taken away.
            const float *r = p.random, s = age * age / (2 * kPi);
            float by[4];
            _mm_storeu_ps(by, cosine(_mm_setr_ps(r[2] - 0.75f + r[2] * s, r[0] - 0.75f + r[1] * s, r[1] - 0.75f + r[0] * s, 0)));
            speed = speed + V3{f_.kicks.amount[0] * by[0], f_.kicks.amount[1] * by[1], f_.kicks.amount[2] * by[2]};
        }
        // The emitter is where it is now, its particle's space where it was born.
        const auto there = [&](const float* place, bool stays) {
            return stays && f_.follow == Follow::Nothing ? v3(place) + undone(own, origin(emitter_) - origin(own)) : v3(place);
        };
        if (f_.which & f_.kMagnet) {
            const V3 to = (there(f_.magnet.place, f_.magnet.stays) - at - speed) * (m * f_.magnet.power);
            speed = speed + V3{f_.magnet.on[0] ? to.x : 0, f_.magnet.on[1] ? to.y : 0, f_.magnet.on[2] ? to.z : 0};
        }
        if (f_.which & f_.kDraw) at = at + (there(f_.draw.place, f_.draw.stays) - at) * (m * f_.draw.part);
        if (f_.which & f_.kSpin) {
            const float turn = m * f_.spin.angle, c = std::cos(turn), s = std::sin(turn);
            float &a = f_.spin.axis == 0 ? at.y : f_.spin.axis == 1 ? at.z : at.x, &b = f_.spin.axis == 0 ? at.z : f_.spin.axis == 1 ? at.x : at.y;
            const float na = a * c + b * s, nb = b * c - a * s, size = std::sqrt(na * na + nb * nb), out = size > 0 ? 1 + m * f_.spin.outwards / size : 1.0f;
            a = na * out;
            b = nb * out;
        }
        const V3 shift = f_.follow == Follow::Nothing ? origin(own) : origin(emitter_);
        if (f_.which & f_.kSwirl) {
            const auto& w = f_.swirl;
            const V3 from = w.world ? turned(own, at) + shift : at;
            const float start = w.any_start ? w.start * p.random[0] : w.start;
            const V3 v = swirl_at(f_.table->data(), from * w.scale + v3(w.speed) * time + V3{start, start, start});
            const V3 by = {v.x * w.amount[0], v.y * w.amount[1], v.z * w.amount[2]};
            speed = speed + (w.world ? undone(own, by) : by) * dt_;
        }
        if (f_.which & f_.kGround) {
            const auto& g = f_.ground;
            const float above = (g.world ? dot(row(own, 1), at) + shift.y : at.y) - g.height;
            if (above < 0 && g.ends) p.life = 0;
            if (above < 0 && !g.ends) {
                at.y -= above;
                speed = {speed.x * g.friction, -speed.y * g.friction * g.bounce, speed.z * g.friction};
            }
        }
        const V3 gone = (at - was) * (1 / dt_);
        const float all = std::abs(at.x) + std::abs(at.y) + std::abs(at.z) + std::abs(speed.x) + std::abs(speed.y) + std::abs(speed.z);
        if (!(all < 1e12f)) {             // also not a number
            p.life = -1;
            return;
        }
        for (int i = 0; i < 3; ++i) {
            p.place[i] = (&at.x)[i];
            p.velocity[i] = (&speed.x)[i];
            way[i] = (&gone.x)[i];
        }
    }

private:
    V3 sway(const Particle& p, float age, float time) const {
        const __m128 r = _mm_loadu_ps(p.random), period = _mm_set1_ps(f_.sway.period);
        __m128 sum;
        if (!f_.sway.together) {
            sum = waves_.at(_mm_add_ps(_mm_mul_ps(r, period), _mm_set1_ps(age + 0.5f * dt_)));
        } else {
            const __m128 spread = _mm_mul_ps(_mm_sub_ps(_mm_add_ps(r, r), _mm_set1_ps(1)), _mm_set1_ps(f_.sway.period * 0.01f * f_.sway.spread));
            const __m128 first = _mm_add_ps(_mm_add_ps(_mm_set1_ps(time * f_.sway.period * 0.01f * f_.sway.speed), spread), _mm_mul_ps(_mm_setr_ps(0, 0.31415f, 0.92653f, 0), period));
            sum = waves_.at(_mm_add_ps(first, _mm_set1_ps(age + 0.5f * (dt_ + rise_))));
            if (rise_ != 0) sum = _mm_add_ps(sum, start_.at(_mm_add_ps(first, _mm_set1_ps(0.5f * rise_))));   // where it was born goes along the waves too
        }
        float to[4];
        _mm_storeu_ps(to, sum);
        return {to[0] * f_.sway.amount[0], to[1] * f_.sway.amount[1], to[2] * f_.sway.amount[2]};
    }

    const ParticleForces& f_;
    const ParticleAxes& emitter_;
    V3 pull_;
    float dt_, keeps_, rise_ = 0;
    Waves waves_ = {}, start_ = {};
};

void move_one(const Particles& all, const ParticleMove& m) {
    if (m.kind >= all.kinds.size() || !all.kinds[m.kind]) return;
    const ParticleKind& kind = *all.kinds[m.kind];
    if (!m.particles || !kind.forces || !(m.step >= 0)) return;
    const ParticleForces& f = *kind.forces;
    if (f.which & f.kSwirl && (!f.table || f.table->size() < 32 * 32 * 32)) return;
    MovedParticles& to = *m.particles;
    const bool own_axes = f.follow != ParticleForces::Follow::Emitter;
    const auto lives = [](const Particle& p, float time) { return time >= p.born && time - p.born <= p.life; };
    std::optional<Step> missing;          // the last that was needed, mostly the only one
    float missing_step = 0;
    // From one time to another, in steps that a slow frame could have as well.
    const auto catch_up = [&](Particle& p, float* way, const ParticleAxes* axes, float from) {
        const float missed = m.time - from;
        if (!(missed > kAsGood)) return;
        const int steps = std::min(static_cast<int>(std::ceil(std::min(missed, 1e6f) - kAsGood)), kMostMissed);
        const float step = missed / static_cast<float>(steps);
        if (!missing || missing_step != step) missing.emplace(kind, f, m.axes, m.turn, missing_step = step);
        for (int i = 0; i < steps && lives(p, from + step * static_cast<float>(i)); ++i) (*missing)(p, way, axes, from + step * static_cast<float>(i));
    };

    const uint32_t taken = to.taken.load(std::memory_order_relaxed);
    if (size_t{m.first} + m.count > all.births.size() || m.born < taken) return;
    const float was = taken ? to.time : m.time;
    if (m.time - was > kAsGood)
        for (size_t i = 0; i < to.particles.size(); ++i) catch_up(to.particles[i], to.ways[i].data(), own_axes ? &to.axes[i] : nullptr, was);
    for (uint32_t i = 0; i < m.count; ++i) {
        const ParticleBirth& b = all.births[m.first + i];
        if (b.number < taken) continue;   // a frame before brought it
        if (b.at >= to.particles.size()) {
            Particle none = {};
            none.life = -1;
            to.particles.resize(b.at + 1, none);
            to.ways.resize(b.at + 1);
            if (own_axes) to.axes.resize(b.at + 1);
        }
        to.particles[b.at] = b.particle;
        to.ways[b.at] = {b.way[0], b.way[1], b.way[2], 0};
        if (own_axes) to.axes[b.at] = b.axes;
        if (m.tinted) {
            if (to.tints.size() < to.particles.size()) to.tints.resize(to.particles.size(), {1, 1, 1, 1});
            to.tints[b.at] = b.tint;
        }
        catch_up(to.particles[b.at], to.ways[b.at].data(), own_axes ? &to.axes[b.at] : nullptr, std::max(b.from, b.particle.born));
    }
    const float now = m.time + m.step;
    if (m.step > 0 && (!taken || now - was > kAsGood * m.step)) {
        const Step go(kind, f, m.axes, m.turn, m.step);
        const size_t count = to.particles.size();
        shared_out((count + kShare - 1) / kShare, helpers_for(count), [&](size_t part) {
            for (size_t i = part * kShare, end = std::min(i + kShare, count); i < end; ++i)
                if (Particle& p = to.particles[i]; lives(p, m.time)) go(p, to.ways[i].data(), own_axes ? &to.axes[i] : nullptr, m.time);
        });
    }
    to.time = std::max(was, now);
    to.taken.store(m.born, std::memory_order_release);
}
}  // namespace

void move_particles(const Particles& all) {
    size_t sum = 0;
    for (const ParticleMove& m : all.moves) sum += m.particles ? std::max<size_t>(m.particles->particles.size(), m.count) : 0;
    shared_out(all.moves.size(), helpers_for(sum), [&](size_t i) { move_one(all, all.moves[i]); });
}

}  // namespace nxrt::own
