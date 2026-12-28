// SPDX-License-Identifier: GPL-3.0-or-later
// Who pushes grass and leaves aside. People leave their places in a list while the game's own frame runs, all of them before anything is drawn. A
// render task of its own then draws the list into a picture and empties it, before the main task starts the render graph. So the list is copied in
// that task, and the depth pass's reader gets it from here.
#pragma once
#include "ObeliskChamber_own_reader.h"
#include "nxrt/hooks.h"
#include "nxrt/log.h"
#include "nxrt/own_takeover.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <mutex>

namespace nxrt::games::ObeliskChamber::own_read {
namespace pushes {

// map: the object with the list and its settings. False: something in it cannot be right, and `out` is unchanged.
inline bool read(Reader& r, Addr map, own::PlantPushes& out) {
    constexpr uint32_t kMost = 256;                            // that the game keeps
    if (r.get<uint8_t>(map, 8) != 1) return false;
    const Addr first = r.ptr(map, 16), last = r.ptr(map, 24);
    const float side = r.get<float>(map, 0);                   // of the square of ground, meters, and its cells
    const int32_t cells = r.get<int32_t>(map, 4);
    const auto corner = r.get<std::array<float, 3>>(map, 96);
    const auto fades = r.get<std::array<float, 2>>(map, 168);  // how fast, and the seconds of this frame
    const auto bends = r.get<std::array<float, 2>>(map, 176);
    const uint64_t count = (last - first) / 32;
    if (!r.ok || last < first || (last - first) % 32 || count > kMost) return false;
    if (!(side >= 1 && side <= 1000) || cells < 1 || cells > 4096) return false;
    for (const float v : {corner[0], corner[2], fades[0], fades[1], bends[0], bends[1]})
        if (!std::isfinite(v) || std::abs(v) > 1e6f) return false;
    own::PlantPushes p;
    p.corner[0] = corner[0];
    p.corner[1] = corner[2];
    // In each of its frames, for which play is made with 30 in a second, the game takes a share of the old ones and adds one. Ours is right for a
    // frame of any length: two halves of a frame give the same as the whole one, and nothing happens while the clock stands still.
    p.share = std::clamp(fades[0], 0.0f, 1.0f);
    p.clock = std::clamp(fades[1], 0.0f, 0.1f) * 30;           // of this frame alone
    p.lasts(p.clock);
    p.grass = bends[0];
    p.leaves = bends[1];
    // The first sixteen that reach the square, as in the game. It has sorted them already, by how far they are from the place that the square
    // lies around, up to its last whole meter, and by their height above that place as well.
    const float per_meter = static_cast<float>(cells) / side, last_cell = static_cast<float>(cells);
    for (uint64_t i = 0; i < count && p.count < p.points.size(); ++i) {
        const auto v = r.get<std::array<float, 5>>(first, i * 32);
        if (!r.ok) return false;
        const float reach = std::trunc(v[4] * per_meter);      // whole cells to each side of the one in the middle
        const auto meets = [&](float at, float low) {
            const float middle = std::trunc((at - low) * per_meter - 0.5f);
            return middle - reach <= last_cell && middle + reach >= 0;   // also where the first cell is the one after the last, as in the game
        };
        if (std::isfinite(v[1]) && meets(v[0], corner[0]) && meets(v[2], corner[2])) p.points[p.count++] = {v[0], v[1], v[2], v[4]};
    }
    out = p;
    return true;
}

// The lists as they were when the game's own task was about to use them, one of each place, for the next graph that starts on this thread: the main task runs
// both, one after the other. When no graph comes for them they end with the next frame: another place can lie at the same address later. Not with their own
// frame, because the game may ask for a present between the two, from another thread.
struct Ready {
    Addr map = 0;                                              // whose list it is. 0: that could not be read
    bool cut_short = false;                                    // the game gave memory back meanwhile. There is no list then
    uint32_t frame = 0;                                        // own::frame_number() then
    own::PlantPushes list;
};
struct Pending {
    std::array<Ready, 4> of;                                   // the oldest first. The game draws one place, seldom two
    size_t count = 0;
    template<class Which> void take_out_if(Which which) { count = static_cast<size_t>(std::remove_if(of.begin(), of.begin() + count, which) - of.begin()); }
    void take_out(Addr map) { take_out_if([&](const Ready& r) { return r.map == map; }); }
    void take_out_old(uint32_t frame) { take_out_if([&](const Ready& r) { return frame - r.frame > 1; }); }
    void put(const Ready& r) {
        take_out(r.map);
        if (count == of.size()) take_out(of[0].map);
        of[count++] = r;
    }
    const Ready* find(Addr map) const {
        const auto end = of.begin() + count, i = std::find_if(of.begin(), end, [&](const Ready& r) { return r.map == map && !r.cut_short; });
        return map && i != end ? &*i : nullptr;
    }
    bool cut_short() const { return std::any_of(of.begin(), of.begin() + count, [](const Ready& r) { return r.cut_short; }); }
};
inline thread_local Pending t_pending;
// What all graphs count together.
struct Counted {
    std::mutex mutex;
    uint32_t graphs = 0, emptied = 0;                          // PlantPushes::number and emptied
    double clock = 0;                                          // PlantPushes::clock
};
inline Counted g_counted;

// faults_before: faults() before `map` was looked for. emptied: the game forgets the old pushes in this frame.
inline void keep_list(Addr map, uint32_t faults_before = faults(), bool emptied = false) {
    if (emptied) {
        const std::lock_guard<std::mutex> lock(g_counted.mutex);
        ++g_counted.emptied;
    }
    Ready now;
    bool ok = false;
    guarded([&] {
        Reader r;
        ok = read(r, map, now.list);
    });
    now.map = map;
    now.frame = own::frame_number();
    t_pending.take_out_old(now.frame);
    now.cut_short = faults() != faults_before;
    if (ok || now.cut_short) t_pending.put(now);
    else if (map) t_pending.take_out(map);
}
// map: of the place that is drawn now. When it cannot be read, nobody pushes and the footprints go. given: gets who pushes in this graph.
// PlantPushes::number keeps its scenes from counting twice: which of them is drawn is not known yet.
// cut_short: gets whether the list of this place may be one of those that were. The lists are for this graph only.
inline bool begin_graph(Addr map, own::PlantPushes& given, bool* cut_short = nullptr) {
    own::PlantPushes p;
    bool ok = false;
    guarded([&] {
        Reader r;
        ok = map && read(r, map, p);
    });
    if (!ok) p = {};
    p.count = 0;
    t_pending.take_out_old(own::frame_number());
    const Ready* const mine = t_pending.find(map);
    if (ok && mine) {
        p.count = mine->list.count;
        p.points = mine->list.points;
    }
    p.place = ok ? map : 0;
    if (cut_short) *cut_short = !mine && t_pending.cut_short();
    t_pending.count = 0;
    const std::lock_guard<std::mutex> lock(g_counted.mutex);
    g_counted.graphs = std::max(g_counted.graphs + 1, 1u);
    p.number = g_counted.graphs;
    p.clock = g_counted.clock += p.clock;
    p.emptied = g_counted.emptied;
    given = p;
    static bool seen = false;
    if (p.count && !seen) {
        seen = true;
        NXLOG_I("own", "%u people push plants aside, at first at %.2f %.2f %.2f", p.count, p.points[0][0], p.points[0][1], p.points[0][2]);
    }
    return ok;
}

// In the task that empties the list. It runs before the graph, on the same thread, and not in each picture.
inline int list_ready(::Ctx* c, uint64_t, void*) {
    if (!own::wanted()) return 0;
    const uint32_t before = faults();
    Addr map = 0;
    bool emptied = false;
    guarded([&] {
        Reader r;
        const Addr m = r.ptr(c->x[20], 32);
        const bool e = r.get<uint8_t>(c->x[20], 0x4c4) == 1;   // set at a cut to another kind of view, and taken back at the end of this task
        if (r.ok) map = m, emptied = e;
    });
    keep_list(map, before, emptied);
    return 0;
}

// At the start of a render graph. mine: gets who pushes in it. False: the game gave memory back while this was read, or while the list was.
inline bool graph_start(own::PlantPushes& mine) {
    const uint32_t before = faults();
    Addr map = 0;
    guarded([&] {
        Reader r;
        const Addr world = r.ptr(r.ptr(kMain, own_addresses().kWorldSlot), 0), last = r.ptr(world, 32);
        const Addr m = last >= 8 ? r.ptr(r.ptr(r.ptr(last - 8, 0), 40), 480) : 0;
        if (r.ok) map = m;
    });
    static std::atomic<uint32_t> failed{0};
    bool cut_short = false;
    if (!begin_graph(map, mine, &cut_short))
        if (const uint32_t n = ++failed; n % 10000 == 0) NXLOG_W("own", "nobody could be read who pushes plants aside (%u times)", n);
    return !cut_short && faults() == before;
}

}  // namespace pushes
}  // namespace nxrt::games::ObeliskChamber::own_read
