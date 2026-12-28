// SPDX-License-Identifier: GPL-3.0-or-later
// [gfx] own_renderer: which cubes light which part of a place, read at the depth pass (own_surroundings.h).
//
// The deferred pass gets the boxes and their cubes' handles in a uniform block. The block keeps the boxes of the place before, so a box counts only
// when this place still lists the cubes it uses. A fixed exposure reads only diffuse light. The table also gives the texture objects behind the handles.
#include "ObeliskChamber_own_reader.h"

#include <algorithm>
#include <cmath>

#include "nxrt/log.h"

namespace nxrt::games::ObeliskChamber::own_read {
namespace {
constexpr uint32_t kMaxNodes = 512;
constexpr uint64_t kBlockBytes = 0x380;

uint64_t tagged(Reader& r, Addr texture, uint32_t id) {
    const auto h = r.get<nvn::be::GuestHeader>(texture, 0);
    if (!r.ok || id > 0xfffff || h.magic != nvn::be::kGuestMagic || h.kind != static_cast<uint32_t>(nvn::be::Texture::kKind) || !h.host) return 0;
    return (uint64_t{own::texture_tag(reinterpret_cast<uint64_t>(h.host))} << 32) | id;
}

// A cube of the game's and the first number it is registered under.
uint64_t cube(Reader& r, Addr owner, uint32_t offset) {
    const Addr picture = r.ptr(owner, offset);
    if (r.ptr(picture, 0) != kMain + own_addresses().kColorBuffer) return 0;
    const Addr first = r.ptr(picture, 96), texture = r.ptr(picture, 40);
    if (r.ptr(first, 0) != texture) return 0;
    return tagged(r, texture, r.get<uint32_t>(first, 8));
}

}  // namespace

void read_cube_places(Addr environment, CubePlaces& out) {
    Reader r;
    const auto size = r.get<uint64_t>(environment, 0x320);
    const Addr root = r.ptr(environment, 0x318);
    out.size = r.ok ? size : 0;
    if (!r.ok || !size || size > kMaxCubePlaces || !root) return;
    std::array<Addr, kMaxCubePlaces> stack;
    uint32_t top = 0, seen = 0;
    stack[top++] = root;
    while (top) {
        if (seen == size) return;              // more than it says: a circle, or a tree that is being changed
        const Addr node = stack[--top];
        ++seen;
        Reader e;                              // one that is being filled does not cost the others
        const auto number = e.get<uint32_t>(node, 32);
        const Addr owner = e.ptr(node, 40);
        if (e.ok && owner) {
            Reader diffuse, mirrored;
            const CubePlace p = {number, cube(diffuse, owner, 0x328), cube(mirrored, owner, 0x330)};
            out.list[out.count++] = p;
            if (p.diffuse && p.mirrored) ++out.pairs;
        }
        for (const uint32_t side : {0u, 8u}) {
            const Addr next = r.ptr(node, side);
            if (!r.ok || (next && top == stack.size())) return;
            if (next) stack[top++] = next;
        }
    }
    out.whole = seen == size;
}

namespace {
// The boxes' block of this frame, from the passes of the graph that shade this view with it. There can be several views in a graph, each with a
// scene block of its own; a pass has the holder of its view's as the depth pass has it. See-through things' passes do not name it and are not asked.
struct Block {
    Addr at = 0, fixed = 0;
    bool ambiguous_fixed = false;
    uint32_t others = 0;                   // passes that shade another view
    bool unclear = false;                  // this view's passes have different ones
};
Block find_block(Addr task, Addr scene, bool fixed) {
    struct Kind { uint32_t table, scene, holder; };
    const Kind kKinds[] = {{own_addresses().kForwardNode, 88, 264}, {own_addresses().kDeferredNode, 192, 248}};
    Block out;
    if (task < 32 || !scene) return out;
    Reader r;
    const Addr graph = r.ptr(task - 32, 0), begin = r.ptr(graph, 48), end = r.ptr(graph, 56);
    if (!r.ok || end <= begin || (end - begin) % 8 || (end - begin) / 8 > kMaxNodes || !r.span(begin, end - begin)) return out;
    for (Addr at = begin; at < end; at += 8) {
        Reader n;
        const Addr node = n.ptr(at, 0), table = n.ptr(node, 0);
        // The spot pass has its own room block for a fixed target.
        // Match its scene holder before taking the rows for this view.
        const Kind spot{own_addresses().kSpotNode, 128, 152};
        const bool meter = fixed && table == kMain + spot.table;
        const Kind* k = meter ? &spot : std::ranges::find_if(kKinds, [&](const Kind& i) { return kMain + i.table == table; });
        if (!n.ok || k == std::end(kKinds) || !(n.get<uint8_t>(node, 84) & 1)) continue;
        if (n.ptr(node, k->scene) != scene) {
            ++out.others;
            continue;
        }
        const Addr holder = n.ptr(node, k->holder);
        if (n.ptr(holder, 0) != kMain + own_addresses().kBufferHolder) continue;
        const Addr ring = n.ptr(holder, 40);
        const auto side = n.get<uint32_t>(ring, 16);
        if (!n.ok || side > 1) continue;
        const auto block = n.get<std::array<uint64_t, 2>>(ring, 24 + 16 * side);
        if (!n.ok || block[1] != kBlockBytes || !n.span(block[0], block[1])) continue;
        if (meter) {
            if (out.fixed && out.fixed != block[0]) out.ambiguous_fixed = true;
            out.fixed = block[0];
            continue;
        }
        if (out.at && out.at != block[0]) out.unclear = true;
        out.at = block[0];
    }
    if (out.unclear) out.at = 0;
    if (out.ambiguous_fixed) out.fixed = 0;
    return out;
}
void read_rows(Addr block, uint32_t limit, const CubePlaces& places, uint32_t known, own::Surroundings& s, uint32_t& invalid, bool selected, bool meter = false) {
    if (!limit) {
        s.read = true;
        return;
    }
    Reader b;
    using Rows = std::array<std::array<float, 4>, own::Surroundings::kMaxBoxes>;
    using Handles = std::array<uint64_t, own::Surroundings::kMaxBoxes>;
    const auto center = b.get<Rows>(block, 0), half = b.get<Rows>(block, 128), below = b.get<Rows>(block, 256), above = b.get<Rows>(block, 384);
    const auto walls = b.get<Rows>(block, 512), opposite = b.get<Rows>(block, 640);
    const auto mirrored = b.get<Handles>(block, 768), diffuse = b.get<Handles>(block, 832);
    s.read = b.ok && known && (meter || places.pairs);

    for (uint32_t i = 0; s.read && i < limit; ++i) {
        if (!meter && !diffuse[i] && !mirrored[i]) {
            if (selected) ++invalid;
            continue;
        }
        const float number = center[i][3];
        const auto end = places.list.begin() + known;
        const auto p = std::find_if(places.list.begin(), end, [&](const CubePlace& q) { return static_cast<float>(q.number) == number; });
        // Only the diffuse texture belongs to a fixed reading. A missing one
        // still occupies its volume so neighbours cannot inherit its share.
        if (p == end || (p->diffuse && (!meter || diffuse[i]) && ((p->diffuse ^ diffuse[i]) & 0xfffff)) ||
            (!meter && (!p->diffuse || !p->mirrored || ((p->mirrored ^ mirrored[i]) & 0xfffff)))) {
            ++s.left_over;
            continue;
        }
        own::Surroundings::Box box;
        bool sane = true;
        for (int j = 0; j < 3; ++j) {
            box.center[j] = center[i][j];
            box.half[j] = half[i][j];
            box.fade_below[j] = below[i][j];
            box.fade_above[j] = above[i][j];
            sane = sane && std::abs(box.center[j]) <= 1e7f && box.half[j] >= 0 && box.half[j] <= 1e7f &&
                   box.fade_below[j] >= 0 && box.fade_below[j] <= 1e7f && box.fade_above[j] >= 0 && box.fade_above[j] <= 1e7f;
        }
        box.weight[0] = half[i][3];
        box.weight[1] = below[i][3];
        for (const float w : box.weight) sane = sane && w >= 0 && w <= 1e3f;
        if (!sane) {
            ++invalid;
            continue;
        }
        if (box.weight[0] == 0 && box.weight[1] == 0) continue;
        // Walls that cannot be right leave the room without them, not the place without the room.
        box.has_walls = !meter && walls[i][3] > 0;
        for (int j = 0; j < 3; ++j) box.has_walls = box.has_walls && std::abs(walls[i][j]) <= 1e7f && std::abs(opposite[i][j]) <= 1e7f;
        for (int j = 0; box.has_walls && j < 3; ++j) {
            box.walls[0][j] = walls[i][j];
            box.walls[1][j] = opposite[i][j];
        }
        box.diffuse = meter && !diffuse[i] ? 0 : p->diffuse;
        box.mirrored = p->mirrored;
        s.boxes[s.count++] = box;
    }
}
}  // namespace

void own_read_surroundings(const ::Ctx& c, own::Surroundings& out) {
    const Addr task = c.x[20], inputs = c.x[21];
    own::Surroundings s;
    Reader r;
    const Addr argument = r.ptr(task, 80);
    if (r.ptr(task, 56) == inputs) s.mirrored = tagged(r, r.ptr(argument, 64), r.get<uint32_t>(argument, 72));
    Reader e;
    const Addr environment = e.ptr(e.ptr(e.ptr(inputs, 96), 8), 288);
    CubePlaces places;
    if (e.ok) read_cube_places(environment, places);
    const uint32_t known = places.whole ? places.count : 0;
    Reader v;
    Reader settings;
    const Addr view_settings = settings.ptr(argument, 8);
    const bool fixed = settings.get<uint8_t>(view_settings, 112) && settings.get<uint8_t>(view_settings, 113) && settings.ok;
    const Block found = find_block(task, v.ptr(inputs, 0), fixed);
    const Addr block = found.at;
    // The uniform block keeps rows from earlier views. A room outside
    // this frame's culling list can still own two valid textures here.
    // The active prefix belongs to the camera (+24), separately from the
    // exposure target (+32). Both lists store their count after eight IDs.
    Reader view;
    const auto selected = view.get<uint32_t>(view.ptr(argument, 24), 32);
    const bool selection = view.ok && selected <= own::Surroundings::kMaxBoxes;
    const uint32_t limit = selection ? selected : own::Surroundings::kMaxBoxes;
    uint32_t invalid = 0;
    read_rows(block, limit, places, known, s, invalid, selection);
    if (fixed) {
        Reader target;
        const Addr list = target.ptr(argument, 32);
        const auto count = target.get<uint32_t>(list, 32);
        // Before selection the game clears the count and sets the whole-place index to -1.
        const bool pending = !count && places.size && target.get<int32_t>(list, 36) == -1;
        if (target.ok && !pending && count <= own::Surroundings::kMaxBoxes) {
            own::Surroundings meter;
            uint32_t bad_rows = 0;
            read_rows(found.fixed, count, places, known, meter, bad_rows, true, true);
            s.fixed_read = meter.read && !meter.left_over && !bad_rows;
            std::copy_n(meter.boxes, meter.count, s.fixed);
            s.fixed_count = meter.count;
            invalid += bad_rows + meter.left_over;
        }
    }
    out = s;

    static thread_local uint32_t frames, missing;
    if (!selection) ++missing;
    if (++frames == 1 || frames % 300 == 0) {
        if (missing) NXLOG_W("own", "room selection missing in %u views, checking all rows against this place", missing);
        missing = 0;
        const char* why = s.read ? "" : !places.size ? " (the place has none)" : places.size > kMaxCubePlaces ? " (left out: too many)" : !places.whole ?
                          " (left out: their table could not be walked through)" : !places.pairs ? " (none is ready)" : found.unclear ?
                          " (left out: this view has two lists of boxes)" : found.others ? " (left out: only other views have a list of boxes)" :
                          " (left out: no pass that we know has a list of boxes)";
        NXLOG_I("own", "surroundings: %u boxes, %u of %llu pairs of cubes%s, whole place %s, left over from another place %u, could not be read %u, "
                "with walls of their own %td", s.count, places.pairs,
                static_cast<unsigned long long>(places.size), why,
                s.mirrored ? "read" : "missing", s.left_over, invalid, std::count_if(s.boxes, s.boxes + s.count, [](const auto& b) { return b.has_walls; }));
    }
}

}  // namespace nxrt::games::ObeliskChamber::own_read
