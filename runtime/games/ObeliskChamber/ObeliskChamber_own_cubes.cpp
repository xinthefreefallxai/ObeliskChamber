// SPDX-License-Identifier: GPL-3.0-or-later
// [gfx] own_light_cubes: what our own light cubes are made from (nxrt/own_light_cubes.h), read at the depth pass after the surroundings (update 131072).
//
// A place has a record for each of its rooms: what is seen from the middle of it as three small cube maps, how much of the sky's light comes from each side,
// and the light of the lamps that never change. The game makes the cubes from that with the light of the hour; so do we. The pictures are parts of the
// place's resource. They are copied once, and a frame asks only whether they are still the same.
#include <algorithm>
#include <cmath>
#include <mutex>

#include "ObeliskChamber_own_reader.h"
#include "ObeliskChamber_own_texels.h"
#include "nxrt/log.h"

namespace nxrt::games::ObeliskChamber::own_read {
namespace {
using own::RoomPictures;
constexpr uint32_t kRooms = own::Surroundings::kMaxBoxes * 2 + 1;   // a view's boxes, those of a fixed exposure and the whole place
constexpr uint32_t kFormats[RoomPictures::kPictures] = {kRgba8Srgb, 0xe01, 0xb03}, kPointers[RoomPictures::kPictures] = {112, 128, 144};
constexpr uint32_t kFaceBytes = RoomPictures::kEdge * RoomPictures::kEdge * 4;
constexpr uint32_t kSumStep = 7 * 512;                              // the pictures of nine rooms are 2.6 MB, looked at in every frame. Another place's differ everywhere
constexpr uint32_t kMaxTasks = 4096;

struct PicturesFrom {
    uint32_t loaded = 0;                               // the game's count of the places that it has loaded, so that no copy outlives its place
    Addr pictures[RoomPictures::kPictures] = {};
    uint64_t sum = 0;                                  // another place's can lie at the same address
    Texels texels[RoomPictures::kPictures];
    bool operator==(const PicturesFrom& o) const { return loaded == o.loaded && std::ranges::equal(pictures, o.pictures) && sum == o.sum; }
};
struct Found {
    own::CubeRoom room;
    PicturesFrom from;
    bool open = false;                                 // it has none: the sky is seen all around
};

// A cube map of six faces with one level.
Texels cube_texels(Reader& r, Addr texture, uint32_t format) {
    const Texels t = texels(r, texture, format, 4);
    r.ok = r.ok && t.width == RoomPictures::kEdge && t.height == t.width && r.get<uint32_t>(texture - 0xb0, 0x50) == 6 * kFaceBytes && r.span(t.at, 6 * kFaceBytes);
    return t;
}
bool read_record(Addr record, Found& out) {
    Reader r;
    const auto open = r.get<std::array<float, 6>>(record, 88);
    out.room.lamps = r.get<std::array<float, 27>>(record, 160);
    for (int i = 0; i < 6; ++i) {
        r.ok = r.ok && open[i] >= 0 && open[i] <= 1e3f;
        out.room.open[i] = open[i];
    }
    for (const float v : out.room.lamps) r.ok = r.ok && std::abs(v) < 1e9f;
    const Addr color = r.ptr(record, kPointers[0]);
    if (!r.ok) return false;
    // A place that nobody took pictures of has a small one that is open everywhere.
    Reader small;
    const Texels none = texels(small, color, kFormats[0], 4);
    if (small.ok && none.width < RoomPictures::kEdge) {
        const uint32_t bytes = small.get<uint32_t>(color - 0xb0, 0x50);
        if (!small.span(none.at, bytes)) return false;
        for (uint32_t face = 0; face < 6; ++face)
            for (uint32_t y = 0; y < none.height; ++y)
                for (uint32_t x = 0; x < none.width; ++x) {
                    const Addr alpha = none.texel(x, y, 4) + 3 + uint64_t{face} * (bytes / 6);
                    if (alpha >= none.at + bytes || *reinterpret_cast<const uint8_t*>(alpha)) return false;
                }
        return out.open = true;
    }
    for (uint32_t i = 0; i < RoomPictures::kPictures; ++i) {
        const Addr texture = r.ptr(record, kPointers[i]);
        const Texels t = cube_texels(r, texture, kFormats[i]);
        if (!r.ok) return false;
        out.from.pictures[i] = t.at;
        out.from.texels[i] = t;
        out.from.sum = sum_of(t.at, 6 * kFaceBytes, out.from.sum, kSumStep);
    }
    return true;
}

// The record with this number, in a tree like that of the cubes.
Addr record_of(Reader& r, Addr environment, uint32_t number) {
    Addr node = r.ptr(environment, 0x2f8);
    for (int i = 0; r.ok && node && i < 64; ++i) {
        const auto n = r.get<uint32_t>(node, 32);
        if (n == number) return r.ptr(node, 40);
        node = r.ptr(node, number < n ? 0 : 8);
    }
    return 0;
}

// The hour of the day is with the task that makes the game's cubes of this scene.
bool read_hour(Addr environment, Addr scene, own::LightCubes& out) {
    Reader r;
    const Addr all = r.ptr(kMain, own_addresses().kTasks), begin = r.ptr(all, 24), end = r.ptr(all, 32);
    if (!r.ok || end <= begin || (end - begin) / 8 > kMaxTasks || !r.span(begin, end - begin)) return false;
    static thread_local uint64_t last = 0;             // it hardly ever moves
    for (uint64_t i = 0, count = (end - begin) / 8; i < count; ++i) {
        const uint64_t at = (last + i) % count;
        Reader t;
        const Addr task = t.ptr(t.ptr(t.ptr(begin + 8 * at, 0), 40), 168);
        if (!t.ok || t.ptr(task, 0) != kMain + own_addresses().kProbeTask || t.ptr(task, 32) != scene) continue;
        const float hour = t.get<float>(task, 520);
        const auto hours = t.get<std::array<float, 8>>(t.ptr(environment, 736), 0);
        if (!t.ok || !(hour >= 0 && hour <= 24)) continue;
        last = at;
        for (const float h : hours)
            if (!(h >= 0 && h <= 24)) return false;
        const auto next = std::ranges::find_if(hours, [&](float h) { return h > hour; });
        const uint32_t b = next == hours.end() ? 0 : static_cast<uint32_t>(next - hours.begin()), a = (b + 7) & 7;
        const float since = hour - hours[a], step = hours[b] - hours[a] + (hours[a] > hours[b] ? 24.0f : 0.0f);
        if (!(step > 0)) return false;
        out.hour = hour;
        out.hours[0] = a;
        out.hours[1] = b;
        out.hour_share = std::clamp((since < 0 ? since + 24 : since) / step, 0.0f, 1.0f);
        return true;
    }
    return false;
}

std::shared_ptr<const RoomPictures> pictures_of(const PicturesFrom& from) {
    struct Held { PicturesFrom from; std::shared_ptr<const RoomPictures> pictures; uint64_t used = 0; };
    static std::mutex mutex;
    static std::array<Held, 24> held;                  // 288 KB each
    static uint64_t asked = 0;
    {
        std::lock_guard<std::mutex> lk(mutex);
        for (Held& h : held)
            if (h.pictures && h.from == from) {
                h.used = ++asked;
                return h.pictures;
            }
    }
    auto p = std::make_shared<RoomPictures>();
    p->texels.resize(size_t{RoomPictures::kPictures} * RoomPictures::kTexels);
    if (!guarded([&] {
            uint32_t* to = p->texels.data();
            for (const Texels& t : from.texels)
                for (uint32_t face = 0; face < 6; ++face)
                    for (uint32_t y = 0; y < RoomPictures::kEdge; ++y)
                        for (uint32_t x = 0; x < RoomPictures::kEdge; x += 4, to += 4)   // four lie together
                            std::memcpy(to, reinterpret_cast<const void*>(t.texel(x, y, 4) + uint64_t{face} * kFaceBytes), 16);
        })) return nullptr;
    std::lock_guard<std::mutex> lk(mutex);
    Held& oldest = *std::ranges::min_element(held, {}, &Held::used);
    oldest = {from, p, ++asked};
    return p;
}
}  // namespace

std::shared_ptr<const own::LightCubes> own_read_cubes(const ::Ctx& c, const own::Light& l) {
    auto out = std::make_shared<own::LightCubes>();
    static thread_local std::array<Found, kRooms> found;
    uint32_t count = 0, wanted = 0, unread = 0;
    Addr environment = 0, settings = 0;
    bool hour = false;
    for (Found& f : found) f = {};
    const bool whole = guarded([&] {
        const Addr task = c.x[20], inputs = c.x[21];
        Reader r;
        const Addr scene = r.ptr(r.ptr(inputs, 96), 8);
        environment = r.ptr(scene, 288);
        settings = r.ptr(r.ptr(r.ptr(task, 80), 0), 8);
        const auto loaded = r.get<uint32_t>(environment, 780);
        if (!r.ok || !(hour = read_hour(environment, scene, *out))) return;
        CubePlaces places;
        read_cube_places(environment, places);
        const auto add = [&](uint64_t diffuse, uint64_t mirrored) {
            if (!diffuse || !mirrored || std::any_of(found.begin(), found.begin() + count, [&](const Found& f) { return f.room.diffuse == diffuse; })) return;
            ++wanted;
            // By their textures: the same one can have several numbers.
            const auto end = places.list.begin() + places.count;
            const auto p = std::find_if(places.list.begin(), end, [&](const CubePlace& q) { return q.diffuse && q.mirrored && q.diffuse >> 32 == diffuse >> 32 && q.mirrored >> 32 == mirrored >> 32; });
            Reader t;
            const Addr record = p == end ? 0 : record_of(t, environment, p->number);
            Found& f = found[count];
            if (!record || !read_record(record, f)) {
                f = {};
                ++unread;
                return;
            }
            f.from.loaded = loaded;
            f.room.diffuse = diffuse;
            f.room.mirrored = mirrored;
            ++count;
        };
        const own::Surroundings& s = l.surroundings;
        add(l.irradiance, s.mirrored);
        for (uint32_t i = 0; i < s.count; ++i) add(s.boxes[i].diffuse, s.boxes[i].mirrored);
        for (uint32_t i = 0; s.fixed_read && i < s.fixed_count; ++i) add(s.fixed[i].diffuse, s.fixed[i].mirrored);
    });
    const bool light = whole && hour && count && own_read_cube_light(environment, settings, *out);
    out->rooms.reserve(count);
    for (uint32_t i = 0; light && i < count; ++i) {
        Found& f = found[i];
        if (!f.open && !(f.room.pictures = pictures_of(f.from))) {
            ++unread;
            continue;
        }
        out->rooms.push_back(f.room);
    }
    static thread_local uint32_t frames, bad;
    bad += !light || unread;
    if (++frames == 1 || frames % 300 == 0) {
        NXLOG_I("own", "light cubes: at %.2f, %zu of %u rooms can be made%s, %u views since the last line that lacked some", out->hour, out->rooms.size(), wanted,
                light ? "" : !whole ? " (a read was cut short)" : !hour ? " (the hour is not known)" : !count ? " (no record of a room was found)" : " (the light could not be read)", bad);
        bad = 0;
    }
    return light && !out->rooms.empty() ? out : nullptr;
}

}  // namespace nxrt::games::ObeliskChamber::own_read
