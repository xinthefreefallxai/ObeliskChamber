// SPDX-License-Identifier: GPL-3.0-or-later
// Our own renderer's reader of crowds ([gfx] own_renderer, update 131072): the flat people in the stands of an arena. One object of the game holds
// groups of people that share a picture. They stay where they are, so they are read once and kept (nxrt/own_crowd.h). What each frame compares is
// the lists' places and sizes, and the people of one group in turn.
#include <algorithm>
#include <cmath>
#include <cstring>
#include <iterator>
#include <memory>
#include <vector>

#include "ObeliskChamber_own_reader.h"

namespace nxrt::games::ObeliskChamber::own_read {
namespace {
constexpr uint32_t kGroupBytes = 96, kPersonBytes = 112, kMaxGroups = 256, kNumbers = 9;

struct Group {
    Addr people = 0;
    uint32_t count = 0;                                // that are shown
    uint64_t hash = 0;                                 // of their bytes
    bool operator==(const Group&) const = default;
};
struct Kept {
    Addr object = 0;
    uint64_t used = 0;
    std::vector<Group> groups;
    std::array<float, 16> parent = {};
    uint64_t stamp = 0;
    uint32_t turn = 0;                                 // the group whose people are compared next
    std::shared_ptr<const std::vector<own::CrowdPerson>> people;
};
// A frame's lists can be read by more than one thread, each keeps its own. The same people have the same stamp in all.
struct Crowds {
    std::vector<Kept> kept;
    std::vector<Group> groups;                         // while one is read: a read that is cut short leaves its memory here
    std::vector<own::CrowdPerson> people;
    uint64_t reads = 0;
};
thread_local Crowds t_crowds;

uint64_t mix(uint64_t h, uint64_t v) {
    h = (h ^ v) * 0x9e3779b97f4a7c15;
    return h ^ h >> 32;
}
uint64_t hash_of(Addr at, uint64_t bytes) {            // of readable memory, in steps of 16
    uint64_t a = 0x100000001b3, b = 0xcbf29ce484222325;
    for (uint64_t i = 0; i < bytes; i += 16) {
        uint64_t v[2];
        std::memcpy(v, reinterpret_cast<const void*>(at + i), sizeof v);
        a = mix(a, v[0]);
        b = mix(b, v[1]);
    }
    return mix(a, b);
}

// One of the two textures. The board has its own, which take the place of the material's as soon as they are set. Without them the material has only the
// small stand-ins that every one has.
uint64_t texture_handle(Reader& r, Addr board, Addr textures, Addr samplers, uint32_t i) {
    const bool own = r.get<uint8_t>(board, 216 + 24 * i) == 1;
    const Addr at = own ? board + 200 + 24 * i : textures + 16 * i;
    const Addr object = r.ptr(at, 0);
    const auto id = r.get<uint32_t>(at, 8), sampler = own ? r.get<uint32_t>(board, 368) : r.get<uint32_t>(samplers, 8 * i);
    const auto header = r.get<nvn::be::GuestHeader>(object, 0);
    if (!r.ok || header.magic != nvn::be::kGuestMagic || header.kind != static_cast<uint32_t>(nvn::be::Texture::kKind) || !header.host || id > 0xfffff || sampler > 0xfff) return 0;
    if (own_texture_seen) own_texture_seen(nvn::be::make_texture_handle(id, sampler) | uint64_t{own::texture_tag(reinterpret_cast<uint64_t>(header.host))} << 32, object);
    return nvn::be::make_texture_handle(id, sampler) | uint64_t{own::texture_tag(reinterpret_cast<uint64_t>(header.host))} << 32;
}
}  // namespace

bool own_crowd(Reader& r, Addr object, own::Scene& s) {
    const Addr board = r.ptr(object, 120), first = r.ptr(object, 136), last = r.ptr(object, 144);
    const Addr material = r.ptr(board, 184);
    const Addr numbers = r.ptr(material, 24), numbers_end = r.ptr(material, 32), textures = r.ptr(material, 80), textures_end = r.ptr(material, 88);
    const Addr samplers = r.ptr(material, 104), samplers_end = r.ptr(material, 112);
    if (!r.ok || last < first || (last - first) % kGroupBytes || (last - first) / kGroupBytes > kMaxGroups || numbers_end < numbers + 4 * kNumbers ||
        textures_end < textures + 32 || samplers_end < samplers + 16) return false;
    // Size, middle, rows, columns, pictures of the movement, the first of them, pictures in a sixtieth of a second.
    const auto n = r.get<std::array<float, kNumbers>>(numbers, 0);
    own::Crowd crowd;
    crowd.color = texture_handle(r, board, textures, samplers, 0);
    crowd.normal = texture_handle(r, board, textures, samplers, 1);
    if (!r.ok || !std::ranges::all_of(n, [](float v) { return std::abs(v) < 1e6f; }) || !(n[4] >= 1 && n[5] >= 1 && n[6] >= 1 && n[7] >= 0) || n[4] > 64 || n[5] > 64 ||
        n[6] > 2048 || n[7] > 2048) return false;
    std::copy_n(n.data(), 2, crowd.size);
    std::copy_n(n.data() + 2, 2, crowd.pivot);
    crowd.rows = static_cast<uint32_t>(n[4]);
    crowd.columns = static_cast<uint32_t>(n[5]);
    crowd.pictures = static_cast<uint32_t>(n[6]);
    crowd.first_picture = static_cast<uint32_t>(n[7]);
    crowd.speed = n[8];
    std::array<float, 16> parent = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};   // columns
    if (r.get<uint8_t>(object, 336) == 1) parent = r.get<std::array<float, 16>>(object, 272);
    if (!r.ok || !std::ranges::all_of(parent, [](float v) { return std::abs(v) < 1e7f; })) return false;

    Crowds& all = t_crowds;
    ++all.reads;
    all.groups.clear();
    uint32_t count = 0;
    for (Addr g = first; g < last; g += kGroupBytes) {
        const Addr people = r.ptr(g, 64), end = r.ptr(g, 72);
        const auto share = r.get<float>(g, 52);
        if (r.get<uint8_t>(g, 0) != 1 || r.get<uint8_t>(g, 48) & 1) continue;
        if (!r.ok || end < people || (end - people) % kPersonBytes || (end - people) / kPersonBytes > own::kMostPeople) return false;
        const auto there = static_cast<uint32_t>((end - people) / kPersonBytes);
        const auto shown = share >= 1 ? there : share > 0 ? static_cast<uint32_t>(share * static_cast<float>(there)) : 0u;
        if (!shown) continue;
        if (!r.span(people, uint64_t{shown} * kPersonBytes) || (count += shown) > own::kMostPeople) return false;
        all.groups.push_back({people, shown, 0});
    }
    if (!r.ok) return false;
    auto it = std::ranges::find(all.kept, object, &Kept::object);
    bool same = it != all.kept.end() && it->parent == parent && it->groups.size() == all.groups.size();
    for (size_t i = 0; same && i < all.groups.size(); ++i) same = it->groups[i].people == all.groups[i].people && it->groups[i].count == all.groups[i].count;
    if (same && !all.groups.empty()) {
        const Group& g = it->groups[it->turn++ % it->groups.size()];
        same = hash_of(g.people, uint64_t{g.count} * kPersonBytes) == g.hash;
    }
    if (!same) {
        all.people.clear();
        all.people.reserve(count);
        uint64_t stamp = hash_of(reinterpret_cast<Addr>(parent.data()), sizeof parent);
        for (Group& g : all.groups) {
            stamp = mix(stamp, g.hash = hash_of(g.people, uint64_t{g.count} * kPersonBytes));
            for (uint32_t i = 0; i < g.count; ++i) {
                float in[kPersonBytes / 4];            // four columns, then the three colours
                std::memcpy(in, reinterpret_cast<const void*>(g.people + uint64_t{i} * kPersonBytes), sizeof in);
                if (!std::ranges::all_of(in, [](float v) { return std::abs(v) < 1e7f; })) continue;
                own::CrowdPerson& p = all.people.emplace_back();
                for (int row = 0; row < 3; ++row)
                    for (int column = 0; column < 4; ++column) {
                        const float* v = in + 4 * column;
                        p.world[4 * row + column] = parent[row] * v[0] + parent[4 + row] * v[1] + parent[8 + row] * v[2] + (column == 3 ? parent[12 + row] : 0.0f);
                    }
                std::memcpy(p.colors, in + 16, sizeof p.colors);
            }
        }
        // From here on nothing of the game's is read.
        std::erase_if(all.kept, [&](const Kept& k) { return k.object == object || all.reads - k.used > 1000; });
        all.kept.push_back({object, 0, all.groups, parent, stamp, 0, std::make_shared<const std::vector<own::CrowdPerson>>(all.people)});
        it = all.kept.end() - 1;
    }
    it->used = all.reads;
    crowd.stamp = it->stamp;
    crowd.people = it->people;
    s.crowds.push_back(std::move(crowd));
    return true;
}

}  // namespace nxrt::games::ObeliskChamber::own_read
