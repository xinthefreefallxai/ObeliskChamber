// SPDX-License-Identifier: GPL-3.0-or-later
// Our own renderer's particles that go on from frame to frame (src/gfx/own/own_particle_motion.h): what each force does in a step, against the same
// formulas in double precision, and that frames which are lost, come twice or come late change nothing. All on the CPU.
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <functional>
#include <limits>
#include <memory>
#include <numbers>
#include <vector>

#include "own/own_particle_motion.h"
#include "test_framework.h"
NXTEST_GROUP(gfx_own_motion)

using namespace nxrt;
using Forces = own::ParticleForces;

namespace {
constexpr double kPi = std::numbers::pi;
constexpr own::ParticleAxes kPlain = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
using Three = std::array<double, 3>;

bool is(const float* p, Three to, double by = 1e-4) {
    bool ok = true;
    for (int i = 0; i < 3; ++i) ok = ok && std::abs(p[i] - to[i]) <= by;
    if (!ok) std::printf("      %g %g %g and not %g %g %g\n", p[0], p[1], p[2], to[0], to[1], to[2]);
    return ok;
}

// One emitter and what the reader would say of it.
struct One {
    std::shared_ptr<Forces> forces = std::make_shared<Forces>();
    own::ParticleKind kind;
    std::shared_ptr<own::MovedParticles> particles = std::make_shared<own::MovedParticles>();
    std::vector<own::ParticleBirth> births;            // all so far
    own::ParticleAxes axes = kPlain, turn = kPlain;
    One() { kind.drag = 1; }
    own::Particle& born(Three place, Three velocity = {}, float when = 0, float life = 1000) {
        own::ParticleBirth b = {};
        for (int i = 0; i < 3; ++i) {
            b.particle.place[i] = static_cast<float>(place[i]);
            b.particle.velocity[i] = b.way[i] = static_cast<float>(velocity[i]);
        }
        b.particle.life = life;
        b.particle.born = b.from = when;
        b.particle.momentum = 1;
        b.axes = kPlain;
        b.number = b.at = static_cast<uint32_t>(births.size());
        births.push_back(b);
        return births.back().particle;
    }
    // What a read makes while the renderer has taken so many.
    own::Particles read(float time, float step, uint32_t taken) const {
        own::Particles to;
        auto k = std::make_shared<own::ParticleKind>(kind);
        k->forces = forces;
        to.kinds.push_back(k);
        own::ParticleMove m;
        m.particles = particles;
        m.time = time;
        m.step = step;
        m.axes = axes;
        m.turn = turn;
        for (const own::ParticleBirth& b : births)
            if (b.number >= taken) to.births.push_back(b);
        m.count = static_cast<uint32_t>(to.births.size());
        m.born = static_cast<uint32_t>(births.size());
        to.moves.push_back(m);
        return to;
    }
    own::Particles read(float time, float step) const { return read(time, step, particles->taken.load()); }
    void frame(float time, float step) { own::move_particles(read(time, step)); }
    const own::Particle& at(size_t i) const { return particles->particles[i]; }
    const float* way(size_t i) const { return particles->ways[i].data(); }
};

std::shared_ptr<const std::vector<uint32_t>> table(const std::function<uint32_t(int x, int y, int z, int axis)>& of) {
    auto to = std::make_shared<std::vector<uint32_t>>();
    for (int z = 0; z < 32; ++z)
        for (int y = 0; y < 32; ++y)
            for (int x = 0; x < 32; ++x) to->push_back(of(x, y, z, 0) | of(x, y, z, 1) << 8 | of(x, y, z, 2) << 16);
    return to;
}
}  // namespace

NXTEST(speed_pull_and_drag) {
    One o;
    o.kind.drag = 0.81f;
    o.kind.pull[1] = -2;
    o.born({1, 2, 3}, {4, 5, 6});
    o.frame(0, 0.5f);                                  // the place goes by the speed that it had
    CHECK(is(o.at(0).place, {3, 4.5, 6}) && is(o.at(0).velocity, {3.6, 3.5, 5.4}) && is(o.way(0), {4, 5, 6}));
    o.frame(0.5f, 0.5f);
    CHECK(is(o.at(0).place, {4.8, 6.25, 8.7}) && is(o.at(0).velocity, {3.24, 2.15, 4.86}) && is(o.way(0), {3.6, 3.5, 5.4}));
}

NXTEST(waves) {
    One o;
    o.forces->which = Forces::kSway;
    auto& s = o.forces->sway;
    s.amount[0] = 1; s.amount[1] = 2; s.amount[2] = -3;
    s.period = 40;
    const std::array<float, 3> any = {0.1f, 0.55f, 0.9f};
    const auto wave = [&](double t) {
        double sum = 0;
        for (int i = 0; i < 4; ++i) sum += s.part[i] * std::sin(2 * kPi * t / (s.period * s.length[i]));
        return sum;
    };
    for (const bool together : {false, true}) {
        s.together = together;
        s.speed = 3;
        s.spread = 5;
        o.particles = std::make_shared<own::MovedParticles>();
        o.births.clear();
        own::Particle& p = o.born({0, 0, 0}, {}, 2);
        for (int i = 0; i < 3; ++i) p.random[i] = any[i];
        Three to = {};
        for (float t = 2; t < 8; t += 1.5f) {
            const Three shift = {0, 0.31415, 0.92653};
            for (int i = 0; i < 3; ++i) {
                const double unit = s.period * 0.01;
                const auto at = [&](double time, double age) {
                    return together ? time * unit * s.speed + (2 * any[i] - 1) * unit * s.spread + shift[i] * s.period + age : any[i] * s.period + age;
                };
                to[i] += s.amount[i] * (wave(at(t + 1.5, t + 1.5 - 2)) - wave(at(t + 1.5, 0)) - wave(at(t, t - 2)) + wave(at(t, 0)));
            }
            o.frame(t, 1.5f);
        }
        CHECK(is(o.at(0).place, to, 2e-3) && is(o.at(0).velocity, {0, 0, 0}));
    }
}

NXTEST(kicks_and_drift) {
    One o;
    o.forces->which = Forces::kKicks;
    auto& k = o.forces->kicks;
    k.amount[0] = 1; k.amount[1] = 2; k.amount[2] = 3;
    k.every = 2;
    own::Particle& p = o.born({0, 0, 0});
    p.random[0] = 0.2f; p.random[1] = 0.45f; p.random[2] = 0.7f;
    const auto by = [](double r, double s, double age) { return -std::sin(2 * kPi * r + s * age * age); };
    Three speed = {};
    for (int age = 0; age < 5; ++age) {                // at 0, 2 and 4
        if (age % 2 == 0) {
            speed[0] += by(p.random[2], p.random[2], age);
            speed[1] += 2 * by(p.random[0], p.random[1], age);
            speed[2] += 3 * by(p.random[1], p.random[0], age);
        }
        o.frame(static_cast<float>(age), 1);
        CHECK(is(o.at(0).velocity, speed));
    }
    One d;
    d.forces->which = Forces::kDrift;
    d.forces->drift.way[0] = 2;
    d.born({1, 0, 0}).momentum = 0.5f;
    d.frame(0, 0.5f);
    CHECK(is(d.at(0).place, {1.5, 0, 0}) && is(d.at(0).velocity, {0, 0, 0}) && is(d.way(0), {1, 0, 0}));   // it is not a speed that stays
    // Along the world's axes: the emitter's x is the world's z.
    d.turn = d.axes = {0, 0, 1, 5, 0, 1, 0, 6, -1, 0, 0, 7};
    d.forces->drift.world = true;
    d.frame(0.5f, 0.5f);
    CHECK(is(d.at(0).place, {1.5, 0, 0.5}));
}

NXTEST(to_a_place) {
    One o;
    o.forces->which = Forces::kMagnet;
    auto& m = o.forces->magnet;
    m.place[0] = m.place[1] = m.place[2] = 10;
    m.power = 0.5f;
    m.on[0] = m.on[2] = true;
    o.born({0, 0, 0}, {1, 1, 1});
    o.frame(0, 1);                                     // from 1, with the speed 1: half of the 8 that are missing
    CHECK(is(o.at(0).place, {1, 1, 1}) && is(o.at(0).velocity, {5, 1, 5}));
    One d;
    d.forces->which = Forces::kDraw;
    d.forces->draw.place[1] = 8;
    d.forces->draw.part = 0.25f;
    d.born({4, 0, 0});
    d.frame(0, 1);
    CHECK(is(d.at(0).place, {3, 2, 0}) && is(d.at(0).velocity, {0, 0, 0}) && is(d.way(0), {-1, 2, 0}));
    // The emitter has gone on since the birth: the place goes with it, or stays.
    for (const bool with : {false, true}) {
        One n;
        *n.forces = *d.forces;
        n.forces->follow = Forces::Follow::Nothing;
        n.forces->draw.stays = with;
        n.forces->draw.part = 1;
        n.axes[3] = 100;
        n.born({4, 0, 0});
        n.births[0].axes[3] = 60;
        n.frame(0, 1);
        CHECK(is(n.at(0).place, {with ? 40.0 : 0.0, 8, 0}));
    }
}

NXTEST(around_an_axis) {
    const Three from[] = {{0, 2, 0}, {0, 0, 2}, {2, 0, 0}}, to[] = {{0, 0, -3}, {-3, 0, 0}, {0, -3, 0}};
    for (uint32_t axis = 0; axis < 3; ++axis) {
        One o;
        o.forces->which = Forces::kSpin;
        o.forces->spin.angle = static_cast<float>(kPi);
        o.forces->spin.outwards = 2;
        o.forces->spin.axis = axis;
        o.born(from[axis]);
        o.born({0, 0, 0});                             // on the axis it stays
        o.frame(0, 0.5f);
        CHECK(is(o.at(0).place, to[axis]) && is(o.at(1).place, {0, 0, 0}));
    }
}

NXTEST(speeds_from_a_table) {
    One o;
    o.forces->which = Forces::kSwirl;
    o.forces->table = table([](int x, int y, int z, int axis) { return static_cast<uint32_t>(8 * (axis == 0 ? x : axis == 1 ? y : z)); });
    for (float& a : o.forces->swirl.amount) a = 1;
    const auto entry = [](double i) { return 8 * i / 255 - 0.5; };
    o.born({0.5, 5.5, 31.5});                          // entries have their middles at halves
    o.born({4, 32, 32.5});                             // between two; from the last to the first; mirrored
    o.born({-4.5, 33.5, 40.5});
    o.frame(0, 1);
    CHECK(is(o.at(0).velocity, {entry(0), entry(5), entry(31)}) && is(o.at(1).velocity, {entry(3.5), entry(15.5), entry(31)}));
    CHECK(is(o.at(2).velocity, {entry(4), entry(1), entry(23)}) && is(o.at(0).place, {0.5, 5.5, 31.5}));
    // A table that is not there, or too small: nothing is moved.
    o.forces->table = nullptr;
    o.frame(1, 1);
    o.forces->table = std::make_shared<std::vector<uint32_t>>(100);
    o.frame(1, 1);
    CHECK(is(o.at(0).place, {0.5, 5.5, 31.5}));
}

NXTEST(ground) {
    One o;
    o.forces->which = Forces::kGround;
    auto& g = o.forces->ground;
    g.height = 1;
    g.bounce = 0.5f;
    g.friction = 0.5f;
    o.born({0, 2, 0}, {4, -3, 0});
    o.born({0, 9, 0}, {4, -3, 0});
    o.frame(0, 1);
    CHECK(is(o.at(0).place, {4, 1, 0}) && is(o.at(0).velocity, {2, 0.75, 0}) && is(o.at(1).velocity, {4, -3, 0}));
    g.world = true;                                    // the emitter is 7 below
    o.axes[7] = -7;
    o.frame(1, 1);
    CHECK(is(o.at(1).place, {8, 8, 0}));
    g.world = false;
    g.ends = true;
    o.born({0, 1.5, 0}, {0, -1, 0}, 2);
    o.frame(2, 1);
    CHECK(o.at(2).life == 0 && o.at(1).life == 1000);
}

NXTEST(turned_and_scaled_spaces) {
    One o;
    o.kind.pull[1] = -1;
    o.forces->world_pull = true;
    o.turn = {0, -1, 0, 0, 1, 0, 0, 0, 0, 0, 1, 0};    // its x is up
    o.axes = o.turn;
    o.born({0, 0, 0});
    o.frame(0, 1);
    CHECK(is(o.at(0).velocity, {-1, 0, 0}));
    One n;                                             // of its own axes, and those are twice as long
    n.kind.pull[1] = -1;
    n.forces->world_pull = true;
    n.forces->follow = Forces::Follow::Nothing;
    n.born({0, 0, 0});
    n.births[0].axes = {0, -2, 0, 0, 2, 0, 0, 0, 0, 0, 2, 0};
    n.frame(0, 1);
    CHECK(is(n.at(0).velocity, {-1, 0, 0}));
}

NXTEST(time_that_stands_and_frames_that_are_lost) {
    const auto fresh = [] {
        One o;
        o.kind.drag = 0.9f;
        o.kind.pull[1] = -0.5f;
        o.born({0, 0, 0}, {1, 2, 0});
        return o;
    };
    // The same frame again, or one with births that are here already.
    One a = fresh(), b = fresh();
    a.frame(0, 1);
    const own::Particles late = b.read(0, 1);
    own::move_particles(late);
    own::move_particles(late);
    b.frame(0, 1);
    b.frame(1, 0);                                     // paused
    CHECK(is(b.at(0).place, {1, 2, 0}) && a.at(0).place[1] == b.at(0).place[1] && a.at(0).velocity[1] == b.at(0).velocity[1]);
    // Two are read before the first is drawn. The second brings what the first has brought.
    b.born({5, 5, 5}, {}, 1);
    const own::Particles first = b.read(1, 1, 1);
    b.born({6, 6, 6}, {}, 2);
    const own::Particles second = b.read(2, 1, 1);
    CHECK(second.births.size() == 2);
    own::move_particles(first);
    const float was = b.at(1).velocity[1];
    own::move_particles(second);
    CHECK(was == -0.5f && b.particles->particles.size() == 3 && is(b.at(1).velocity, {0, -0.95, 0}) && is(b.at(2).velocity, {0, -0.5, 0}));
    // One is never drawn: the next does its step as well, also for those that were born in it.
    One c = fresh(), d = fresh();
    for (One* o : {&c, &d}) o->frame(0, 1);
    for (One* o : {&c, &d}) o->born({5, 5, 5}, {1, 0, 0}, 1);
    for (float t = 1; t < 4; ++t) c.frame(t, 1);
    d.frame(3, 1);
    for (size_t i = 0; i < 2; ++i)
        for (int k = 0; k < 3; ++k) CHECK(c.at(i).place[k] == d.at(i).place[k] && c.at(i).velocity[k] == d.at(i).velocity[k] && c.way(i)[k] == d.way(i)[k]);
    // For very long: few steps, but all of the time. One that has ended meanwhile stops there.
    One e;
    e.forces->which = Forces::kDrift;
    e.forces->drift.way[0] = 1;
    e.born({0, 0, 0}, {}, 0, 1e6f);
    e.born({0, 0, 0}, {}, 0, 50);
    e.frame(0, 1);
    e.frame(1000, 1);
    CHECK(is(e.at(0).place, {1001, 0, 0}, 0.01) && e.at(1).place[0] > 40 && e.at(1).place[0] < 80);
    // A clock that went back does not move them.
    e.frame(500, 1);
    CHECK(is(e.at(0).place, {1001, 0, 0}, 0.01));
}

NXTEST(what_is_not_right) {
    One o;
    o.born({0, 0, 0}, {std::numeric_limits<double>::infinity(), 0, 0});
    o.born({1, 1, 1}, {1, 0, 0});
    o.born({2, 2, 2}, {1, 0, 0}, 0, 0.5f);             // it ends between the first two
    o.frame(0, 1);
    CHECK(o.at(0).life < 0 && is(o.at(1).place, {2, 1, 1}) && is(o.at(2).place, {3, 2, 2}));
    o.frame(1, 1);
    CHECK(is(o.at(1).place, {3, 1, 1}) && is(o.at(2).place, {3, 2, 2}));
    own::Particles p = o.read(2, 1);
    p.moves[0].kind = 7;
    own::move_particles(p);
    p.moves[0].kind = 0;
    p.moves[0].step = std::numeric_limits<float>::quiet_NaN();
    own::move_particles(p);
    p.moves[0].step = 1;
    p.moves[0].first = 5;                              // births that the frame does not have
    p.moves[0].count = 3;
    own::move_particles(p);
    p.moves[0].particles = nullptr;
    own::move_particles(p);
    CHECK(is(o.at(1).place, {3, 1, 1}));
    o.frame(3, 1);                                     // the next good one does what all of these did not
    CHECK(is(o.at(1).place, {5, 1, 1}));
}

// As many as the game's files allow for in the worst case, in one emitter or in many, by several threads. Each ends where a single one does.
NXTEST(many) {
    constexpr uint32_t kAll = 65536;
    const auto make = [](One& o, uint32_t count) {
        o.kind.drag = 0.95f;
        o.kind.pull[1] = -0.01f;
        o.forces->which = Forces::kSway | Forces::kSpin | Forces::kSwirl;
        o.forces->sway.amount[0] = 0.01f;
        o.forces->sway.period = 60;
        o.forces->spin.angle = 0.02f;
        for (float& a : o.forces->swirl.amount) a = 0.01f;
        o.forces->table = table([](int x, int y, int z, int axis) { return static_cast<uint32_t>((x * 37 + y * 11 + z * 5 + axis * 91) & 255); });
        o.births.reserve(count);
        for (uint32_t i = 0; i < count; ++i) o.born({i % 7 - 3.0, i % 5 - 2.0, i % 3 - 1.0}, {0.1, 0.2, 0.3}).random[0] = static_cast<float>(i % 11) / 11;
    };
    One alone;
    make(alone, 7 * 5 * 3 * 11);                       // every sort of them once
    for (int f = 0; f < 5; ++f) alone.frame(0.7f * static_cast<float>(f), 0.7f);
    for (const uint32_t emitters : {1u, 256u}) {
        std::vector<One> all(emitters);
        for (One& o : all) make(o, kAll / emitters);
        double ms = 0;
        for (int f = 0; f < 5; ++f) {
            own::Particles p;
            for (const One& o : all) {
                own::Particles one = o.read(0.7f * static_cast<float>(f), 0.7f);
                one.moves[0].kind = static_cast<uint32_t>(p.kinds.size());
                one.moves[0].first = static_cast<uint32_t>(p.births.size());
                p.kinds.push_back(one.kinds[0]);
                p.moves.push_back(one.moves[0]);
                p.births.insert(p.births.end(), one.births.begin(), one.births.end());
            }
            const auto from = std::chrono::steady_clock::now();
            own::move_particles(p);
            ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count();
        }
        size_t wrong = 0;
        for (const One& o : all)
            for (size_t i = 0; i < o.births.size(); ++i)
                for (int k = 0; k < 3; ++k) wrong += o.at(i).place[k] != alone.at(i % alone.births.size()).place[k];
        CHECK_EQ(wrong, size_t{0});
        std::printf("      %u particles of %u emitters: %.2f ms\n", kAll, emitters, ms);
    }
}
