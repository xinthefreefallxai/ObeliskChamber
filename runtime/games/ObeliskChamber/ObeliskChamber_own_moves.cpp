// SPDX-License-Identifier: GPL-3.0-or-later
// [gfx] own_renderer, the game's side: the particles that the game moves with GPU work of its own, one dispatch for each emitter (update 131072).
//
// Once nothing of the game's scene is drawn any more, ours can move them instead (own_particle_motion.h) and the game's step is left out, emitter by
// emitter. The game's processor goes on making new particles, in a ring of places that nobody else writes to then. So a read needs only the emitter's
// clock and those that were born since: far less than all that live. Nothing is written to the game's memory.
//
// The game keeps its step for the emitters that ours does not have: those of the menus, the marks on the ground, and those that no view has shown.
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <unordered_map>

#include "ObeliskChamber_own_reader.h"
#include "nxrt/config.h"
#include "nxrt/hooks.h"
#include "nxrt/log.h"
#include "nxrt/own_takeover.h"

namespace nxrt::games::ObeliskChamber::own_read {
namespace {
constexpr const char* kTag = "own";
constexpr uint32_t kTableEntries = 32 * 32 * 32;
constexpr uint32_t kSteady = 60;                       // reads without the game's scene before ours begins: the two must not take turns
constexpr uint32_t kMostPlaces = 1u << 16;
constexpr uint64_t kForget = 3600;                     // reads

template<class T> T at(const uint8_t* p, uint32_t offset) {
    T v;
    std::memcpy(&v, p + offset, sizeof v);
    return v;
}

// An emitter whose particles ours moves.
struct Mover {
    uint32_t set = 0, number = 0;                      // the game's running numbers of its set and of it in the set. Its address is used again and again
    std::shared_ptr<own::MovedParticles> particles;
    uint32_t born = 0;                                 // before ours began. Their places in the game's memory are for the time `from`
    float from = 0;
    float clock = 0;                                   // at the last look
    uint32_t all = 0;                                  // born by then
    uint64_t used = 0;
    bool dark = false;                                 // one of its particles has a colour below nothing from what made it
};
std::mutex g_mutex;                                    // of the two below. Not held while the game's memory is read
std::unordered_map<Addr, Mover> g_movers;
uint64_t g_read = 0;
std::atomic<bool> g_ours{false};
std::atomic<bool> g_called{false};                     // the hook: the game's code has the place for it
std::atomic<uint64_t> g_left_out{0};
uint32_t g_hook = 0;

struct Name { uint32_t set, number; };
bool name_of(Reader& r, Addr emitter, Name& n) {
    n = {r.get<uint32_t>(r.ptr(emitter, 120), 44), r.get<uint32_t>(emitter, 20)};
    return r.ok;
}

void before_step(::Ctx* c, uint64_t, void*) {
    if (!g_called.load(std::memory_order_relaxed)) g_called.store(true, std::memory_order_relaxed);
    if (!g_ours.load(std::memory_order_acquire) || !(own_moves_forced || own::scene_unneeded())) return;
    const Addr emitter = c->x[2];
    Name n;
    bool ok = false;
    if (!guarded([&] { Reader r; ok = name_of(r, emitter, n); }) || !ok) return;
    std::lock_guard<std::mutex> lk(g_mutex);
    const auto it = g_movers.find(emitter);
    if (it == g_movers.end() || it->second.set != n.set || it->second.number != n.number) return;
    it->second.used = g_read;
    c->x[5] &= ~uint64_t{1};
    ++g_left_out;
}

std::shared_ptr<const std::vector<uint32_t>> table() {
    static std::shared_ptr<const std::vector<uint32_t>> kept;   // one thread reads at a time (own_read_particles)
    static Addr source = 0;
    const Addr kTable = kMain + own_addresses().kSpeeds;
    if (kept && source == kTable) return kept;
    auto to = std::make_shared<std::vector<uint32_t>>(kTableEntries);
    bool ok = false;
    if (!guarded([&] {
            Reader r;
            if (!(ok = r.span(kTable, 3 * kTableEntries))) return;
            const auto* p = reinterpret_cast<const uint8_t*>(kTable);
            for (uint32_t i = 0; i < kTableEntries; ++i) (*to)[i] = uint32_t{p[3 * i + 2]} | uint32_t{p[3 * i + 1]} << 8 | uint32_t{p[3 * i]} << 16;
        }) || !ok) return nullptr;
    for (uint32_t& v : *to) v ^= 0x808080;             // -128 becomes 0
    source = kTable;
    return kept = std::move(to);
}
}  // namespace

bool own_moves_forced = false;

// Settings of forces hang on the emitter's resource, each on a pointer of its own.
std::shared_ptr<const own::ParticleForces> own_forces(Reader& r, Addr resource, uint8_t follow, bool world_pull) {
    using F = own::ParticleForces;
    F f;
    if (follow > 2 || r.ptr(resource, 648)) return nullptr;   // a force that no effect has
    f.follow = static_cast<F::Follow>(follow);
    f.world_pull = world_pull;
    const auto three = [&](Addr p, uint32_t offset, float (&to)[3]) {
        for (uint32_t i = 0; i < 3; ++i) to[i] = r.get<float>(p, offset + 4 * i);
    };
    if (const Addr p = r.ptr(resource, 584)) {
        f.which |= F::kSway;
        three(p, 4, f.sway.amount);
        f.sway.period = static_cast<float>(r.get<int32_t>(p, 16));
        f.sway.together = r.get<uint8_t>(p, 0) == 1;
        f.sway.speed = r.get<float>(p, 20);
        f.sway.spread = r.get<float>(p, 24);
        for (uint32_t i = 0; i < 4 && r.get<uint8_t>(p, 1) == 1; ++i) {
            f.sway.part[i] = r.get<float>(p, 28 + 4 * i);
            f.sway.length[i] = r.get<float>(p, 44 + 4 * i);
        }
    }
    if (const Addr p = r.ptr(resource, 592)) {
        f.which |= F::kKicks;
        three(p, 0, f.kicks.amount);
        f.kicks.every = r.get<int32_t>(p, 12);
    }
    if (const Addr p = r.ptr(resource, 632)) {
        f.which |= F::kDrift;
        f.drift.world = r.get<uint8_t>(p, 0) == 1;
        three(p, 4, f.drift.way);
    }
    if (const Addr p = r.ptr(resource, 600)) {
        f.which |= F::kMagnet;
        f.magnet.stays = r.get<uint8_t>(p, 0) != 0;
        for (uint32_t i = 0; i < 3; ++i) f.magnet.on[i] = r.get<uint8_t>(p, 1 + i) != 0;
        f.magnet.power = r.get<float>(p, 4);
        three(p, 8, f.magnet.place);
    }
    if (const Addr p = r.ptr(resource, 624)) {
        f.which |= F::kDraw;
        f.draw.stays = r.get<uint8_t>(p, 0) != 0;
        three(p, 4, f.draw.place);
        f.draw.part = r.get<float>(p, 16);
    }
    if (const Addr p = r.ptr(resource, 608)) {
        f.which |= F::kSpin;
        f.spin.angle = r.get<float>(p, 0);
        f.spin.axis = r.get<uint32_t>(p, 4);
        f.spin.outwards = r.get<float>(p, 8);
        r.ok = r.ok && f.spin.axis < 3;
    }
    if (const Addr p = r.ptr(resource, 640)) {
        f.which |= F::kSwirl;
        f.swirl.any_start = r.get<uint8_t>(p, 1) != 0;
        f.swirl.world = r.get<uint8_t>(p, 2) != 0;
        three(p, 4, f.swirl.speed);
        three(p, 16, f.swirl.amount);
        f.swirl.scale = r.get<float>(p, 28);
        f.swirl.start = r.get<float>(p, 32);
    }
    if (const Addr p = r.ptr(resource, 616)) {
        f.which |= F::kGround;
        f.ground.ends = r.get<uint8_t>(p, 0) != 0;
        f.ground.world = r.get<uint8_t>(p, 1) != 0;
        f.ground.height = r.get<float>(p, 4);
        f.ground.bounce = r.get<float>(p, 8);
        f.ground.friction = r.get<float>(p, 16);
    }
    float sum = 0;                                     // also not a number
    for (const float* v : {f.sway.amount, f.kicks.amount, f.drift.way, f.magnet.place, f.draw.place, f.swirl.amount, f.swirl.speed}) sum += std::abs(v[0]) + std::abs(v[1]) + std::abs(v[2]);
    for (uint32_t i = 0; i < 4; ++i) sum += std::abs(f.sway.part[i]) + std::abs(f.sway.length[i]);
    for (const float v : {f.sway.speed, f.sway.spread, f.magnet.power, f.draw.part, f.spin.angle, f.spin.outwards, f.swirl.scale, f.swirl.start, f.ground.height, f.ground.bounce, f.ground.friction}) sum += std::abs(v);
    if (!r.ok || !(sum < 1e9f)) return nullptr;
    return std::make_shared<const F>(f);
}
std::shared_ptr<const own::ParticleForces> own_forces_with_table(std::shared_ptr<const own::ParticleForces> f) {
    if (!f || !(f->which & own::ParticleForces::kSwirl)) return f;
    auto with = std::make_shared<own::ParticleForces>(*f);
    with->table = table();
    return with->table ? with : nullptr;
}

bool own_moves_begin() {
    static const bool wanted = config_get_bool("gfx", "own_renderer_uncalled", false);
    static uint32_t steady = 0;
    steady = wanted && own::scene_unneeded() ? steady + 1 : 0;
    const bool ours = own_moves_forced || (g_called.load(std::memory_order_relaxed) && steady > kSteady);
    std::lock_guard<std::mutex> lk(g_mutex);
    ++g_read;
    if (ours != g_ours.load(std::memory_order_relaxed)) {
        g_movers.clear();                              // what ours had goes on from where the game has it
        g_ours.store(ours, std::memory_order_release);
        static uint32_t changes = 0;                   // the log leaves out lines that come too often. The number says how many there were
        NXLOG_I(kTag, "particles: those that the game's GPU work moves are now moved by %s (change %u)", ours ? "ours" : "the game", ++changes);
    }
    return ours;
}

void own_move_starts(Addr emitter) {
    std::lock_guard<std::mutex> lk(g_mutex);
    g_movers.erase(emitter);
}

bool own_move(Addr emitter, uint32_t capacity, uint32_t kind, const own::ParticleAxes& axes, own::Particles& out, uint32_t& move, bool* dark) {
    move = own::kNoMove;
    const size_t births = out.births.size();
    own::ParticleMove m;
    Mover known;
    Name n;
    uint32_t born = 0, places = 0, in_use = 0, next = 0;
    float clock = 0, step = 0;
    bool ok = false, ahead = false;
    if (!guarded([&] {
            Reader r;
            if (!name_of(r, emitter, n) || !r.span(emitter, 0x380 + 64)) return;
            const auto* e = reinterpret_cast<const uint8_t*>(emitter);
            born = at<uint32_t>(e, 28);
            in_use = at<uint32_t>(e, 40);
            places = at<uint32_t>(e, 560);
            next = at<uint32_t>(e, 564);
            clock = at<float>(e, 68);
            step = at<float>(e, 76);
            ahead = at<float>(e, 80) != step;          // it was let run before it was shown: the processor has moved its particles up to now
            for (int i = 0; i < 3; ++i)
                for (int j = 0; j < 3; ++j) m.turn[4 * i + j] = at<float>(e, 896 + 16 * j + 4 * i);
            ok = true;
        }) || !ok) return false;
    if (!born || !in_use) return true;
    if (places > kMostPlaces || in_use > places || in_use > capacity || next >= places || !(std::abs(clock) < 1e9f) || !(step >= 0 && step < 1e4f)) return false;
    for (const float v : m.turn)
        if (!(std::abs(v) < 1e6f)) return false;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        const auto it = g_movers.find(emitter);
        if (it != g_movers.end() && it->second.set == n.set && it->second.number == n.number && clock >= it->second.clock && born >= it->second.all && !(ahead && clock > it->second.clock)) known = it->second;
    }
    if (!known.particles) known = {n.set, n.number, std::make_shared<own::MovedParticles>(), born, ahead ? clock : clock - step, clock, born, 0};
    known.clock = clock;
    known.all = born;
    m.particles = known.particles;
    m.kind = kind;
    m.step = ahead ? 0.0f : step;
    m.time = clock - m.step;
    m.born = born;
    m.axes = axes;
    m.first = static_cast<uint32_t>(births);
    const uint32_t there = std::min({born - known.particles->taken.load(std::memory_order_acquire), born, in_use});   // older ones have lost their places
    ok = false;
    const auto read = [&] {
        Reader r;
        const auto* e = reinterpret_cast<const uint8_t*>(emitter);
        using Four = std::array<float, 4>;
        const auto list = [&](uint32_t offset, uint32_t bytes) {
            const Addr a = at<Addr>(e, offset);
            return a % 4 == 0 && r.span(a, uint64_t{in_use} * bytes) ? reinterpret_cast<const uint8_t*>(a) : nullptr;
        };
        const auto number = [&](const uint8_t* p, uint32_t i) { return at<Four>(p, 16 * i); };
        const uint8_t *place = list(200, 16), *velocity = list(208, 16), *size = list(224, 16), *random = list(232, 16), *turn = list(240, 16), *record = list(176, 32);
        const auto* settings = reinterpret_cast<const uint8_t*>(at<Addr>(e, 160));
        const bool own_axes = at<uint8_t>(settings, 1875) != 0;
        const uint8_t* way = own_by_way(settings) ? list(216, 16) : velocity;   // the last way, which the processor has worked out too
        const uint8_t* tint = (m.tinted = own_tinted(e, settings)) ? list(248, 16) : nullptr;
        const uint8_t* rows[3] = {};
        for (uint32_t i = 0; i < 3 && own_axes; ++i) rows[i] = list(264 + 8 * i, 16);
        if (!r.ok) return;
        for (uint32_t back = there; back--;) {
            const uint32_t i = (next + places - 1 - back) % places, birth = born - 1 - back;
            if (i >= in_use) continue;
            const float own_time = at<float>(record, 32 * i + 8);
            const bool now = own_time > m.time && own_time - m.time < 0.01f * step;   // the clock, taken back by one step, can be a little off
            const float when = now ? m.time : own_time;
            const Four p = number(place, i), v = number(velocity, i), last = number(way, i), s = number(size, i), any = number(random, i), t = number(turn, i);
            const float life = v[3] == own_time ? p[3] : at<float>(record, 32 * i + 12);   // the first is 0 for one that has ended early
            if (!(m.time - when <= life)) continue;
            own::ParticleBirth b = {};
            float sum = std::abs(when);                // also not a number
            for (int j = 0; j < 4; ++j) {
                (j < 3 ? b.particle.place[j] : b.particle.life) = j < 3 ? p[j] : std::trunc(life);
                (j < 3 ? b.particle.velocity[j] : b.particle.born) = j < 3 ? v[j] : std::min(when, clock);
                (j < 3 ? b.particle.size[j] : b.particle.momentum) = s[j];
                b.particle.random[j] = any[j];
                if (j < 3) b.particle.turn[j] = t[j], sum += std::abs(b.way[j] = last[j]);
                sum += (j < 3 ? std::abs(p[j]) + std::abs(v[j]) + std::abs(t[j]) : 0) + std::abs(s[j]) + std::abs(any[j]);
            }
            b.particle.axes = own::kNoAxes;
            for (uint32_t j = 0; j < 12 && own_axes; ++j) sum += std::abs(b.axes[j] = at<float>(rows[j / 4], 16 * i + 4 * (j % 4)));
            if (tint) b.tint = number(tint, i);
            for (const float t : b.tint) sum += std::abs(t);
            if (!(sum < 1e9f)) continue;
            b.at = i;
            b.number = birth;
            b.from = birth < known.born ? known.from : when;
            out.births.push_back(b);
            known.dark = known.dark || b.tint[0] < 0 || b.tint[1] < 0 || b.tint[2] < 0;
        }
        ok = true;
    };
    if (!guarded(read) || !ok) {
        out.births.resize(births);
        return false;
    }
    m.count = static_cast<uint32_t>(out.births.size() - births);
    move = static_cast<uint32_t>(out.moves.size());
    out.moves.push_back(std::move(m));
    if (dark) *dark = known.dark;
    std::lock_guard<std::mutex> lk(g_mutex);
    known.used = g_read;
    g_movers[emitter] = std::move(known);
    return true;
}

// Forgets the emitters that are gone. One that sleeps keeps its particles: the game's memory does not have them where they are.
size_t own_moves_end() {
    std::vector<std::pair<Addr, Name>> old;
    size_t count = 0;
    {
        std::lock_guard<std::mutex> lk(g_mutex);
        count = g_movers.size();
        if (g_read % 256) return count;
        for (const auto& [emitter, m] : g_movers)
            if (g_read - m.used > kForget) old.push_back({emitter, {m.set, m.number}});
    }
    for (const auto& [emitter, known] : old) {
        Name n = {};
        bool ok = false;
        const bool there = guarded([&, e = emitter] { Reader r; ok = name_of(r, e, n); }) && ok && n.set == known.set && n.number == known.number;
        if (there) continue;
        std::lock_guard<std::mutex> lk(g_mutex);
        g_movers.erase(emitter);
    }
    return count;
}
uint64_t own_moves_left_out() { return g_left_out.exchange(0); }

bool own_moves_install(const Registrations& hooks) {
    if (g_hook || !config_get_bool("gfx", "own_renderer_uncalled", false)) return true;
    g_hook = hooks.add_inline(kMain + own_addresses().kEmitter, before_step, nullptr);
    if (!g_hook) NXLOG_W(kTag, "build %s: cannot register emitter inline hook at main+%x", g_build.build_id, own_addresses().kEmitter);
    return g_hook != 0;
}
void own_moves_remove() {
    if (g_hook) hook_remove(g_hook);
    g_hook = 0;
}

}  // namespace nxrt::games::ObeliskChamber::own_read
