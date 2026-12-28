// SPDX-License-Identifier: GPL-3.0-or-later
// Our own renderer's reader of the light behind swung weapons ([gfx] own_renderer, update 131072). In the game it is a model whose bones it puts along the
// way of the weapon: a pair for each line, one at the weapon's root and one at its tip. All that is between them follows from the two, so the lines are read
// and not the model's 1,386 vertices.
#include <algorithm>
#include <cmath>

#include "ObeliskChamber_own_reader.h"

namespace nxrt::games::ObeliskChamber::own_read {
namespace {
constexpr uint32_t kMostVertices = 8192, kMostBones = 1024, kMostLines = 256;

struct Vertex {
    std::array<uint16_t, 2> uv;            // of 65535
    std::array<float, 3> place;            // in the world
};
thread_local std::vector<Vertex> t_ends;

template<class T> T at(const own::Attribute& a, uint32_t vertex) {
    T v;
    std::memcpy(&v, reinterpret_cast<const void*>(a.address + uint64_t{vertex} * a.stride), sizeof v);
    return v;
}

// Where the look's own shader takes the bones' numbers and weights from. It is not where the shaders of people do.
constexpr unsigned kJoints = 6, kWeights = 8;
constexpr uint16_t kAlmostAll = 0xf000;    // of 65535: one end in the game's model has a trace of the bone beside it. The next vertices have 57343

// The vertices that move with one bone (nearly) alone, which are those at the two edges, where they are now.
bool read_ends(Reader& r, const LightSheetMesh& mesh) {
    const Addr shape = r.ptr(mesh.renderer, 0), data = r.ptr(shape, 8), streams = r.ptr(mesh.renderer, 56), end = r.ptr(mesh.renderer, 64);
    if (!r.ok || end <= streams || (end - streams) % 16 || (end - streams) / 16 > 16) return false;
    const auto count = static_cast<uint32_t>((end - streams) / 16);
    const own::Attribute place = read_attribute(r, shape, streams, count, kPosition), uv = read_attribute(r, shape, streams, count, kUv),
                         joints = read_attribute(r, shape, streams, count, kJoints), weights = read_attribute(r, shape, streams, count, kWeights);
    if (!r.ok || place.format != VK_FORMAT_R32G32B32_SFLOAT || uv.format != VK_FORMAT_R16G16_UNORM || joints.format != VK_FORMAT_R8G8B8A8_UINT ||
        weights.format != VK_FORMAT_R16G16B16A16_UNORM) return false;
    uint64_t vertices = kMostVertices + 1;
    for (const own::Attribute* a : {&place, &uv, &joints, &weights}) {
        if (!a->address || !a->stride || !r.span(a->address, a->bytes)) return false;
        const uint64_t size = a == &place ? 12 : a == &weights ? 8 : 4;
        vertices = std::min(vertices, a->bytes < size ? 0 : (a->bytes - size) / a->stride + 1);
    }
    if (!vertices || vertices > kMostVertices) return false;

    // As for people (_own_characters.cpp): this frame's palette of the model's skeleton.
    const Addr transform = shape_transform(r, r.ptr(data, 32), r.get<uint32_t>(shape, 96)), storage = r.ptr(mesh.renderer, 32);
    const auto influences = r.get<uint32_t>(transform, 48);
    const auto [rings, bytes] = r.get<std::array<Addr, 2>>(storage, 64);
    const auto current = r.get<uint32_t>(mesh.model, 600);
    if (!r.ok || !influences || influences > 4 || current >= 3 || !bytes || bytes % 48 || bytes / 48 > kMostBones) return false;
    const Addr bones = r.buffer(r.ptr(rings, uint64_t{current} * 72 + 8), bytes);
    if (!r.span(bones, bytes)) return false;

    t_ends.clear();
    for (uint32_t i = 0; i < vertices; ++i) {
        const auto shares = at<std::array<uint16_t, 4>>(weights, i);
        const size_t most = std::ranges::max_element(shares) - shares.begin();
        if (shares[most] < kAlmostAll || most >= influences) continue;
        const auto joint = at<std::array<uint8_t, 4>>(joints, i)[most];
        if (joint >= bytes / 48) return false;
        float m[12];
        std::memcpy(m, reinterpret_cast<const void*>(bones + uint64_t{joint} * 48), sizeof m);
        const auto p = at<std::array<float, 3>>(place, i);
        Vertex& v = t_ends.emplace_back(Vertex{at<std::array<uint16_t, 2>>(uv, i), {}});
        for (int k = 0; k < 3; ++k) {
            v.place[k] = m[4 * k] * p[0] + m[4 * k + 1] * p[1] + m[4 * k + 2] * p[2] + m[4 * k + 3];
            if (!(std::abs(v.place[k]) < 1e7f)) return false;
        }
    }
    return true;
}
}  // namespace

bool own_light_sheet(Reader& r, const LightSheetMesh& mesh, own::LightSheet& to, const char** why) {
    const auto no = [&](const char* text) {
        if (why) *why = text;
        return false;
    };
    if (!own_light_sheet_look(r.ptr(mesh.renderer, 16), to)) return no("its look");
    if (!read_ends(r, mesh)) return no("its vertices or bones");
    // Lines by where the texture is read along the sheet, the root of each, with the larger v, before its tip. Each end is there as often as the sheet lies
    // on itself.
    std::ranges::sort(t_ends, [](const Vertex& a, const Vertex& b) { return a.uv[0] != b.uv[0] ? a.uv[0] < b.uv[0] : a.uv[1] > b.uv[1]; });
    size_t times = 0;
    while (times < t_ends.size() && t_ends[times].uv == t_ends[0].uv) ++times;
    if (!times || times > 2 || t_ends.size() % (2 * times) || t_ends.size() / (2 * times) < 2 || t_ends.size() / (2 * times) > kMostLines) return no("the number of its lines");
    const uint16_t root = t_ends[0].uv[1], tip = t_ends[times].uv[1];
    to.times = static_cast<uint32_t>(times);
    to.across[0] = root / 65535.0f;
    to.across[1] = tip / 65535.0f;
    to.lines.clear();
    for (size_t i = 0; i < t_ends.size(); i += 2 * times) {
        const Vertex &a = t_ends[i], &b = t_ends[i + times];
        for (size_t k = 0; k < times; ++k)
            if (t_ends[i + k].uv != std::array{a.uv[0], root} || t_ends[i + times + k].uv != std::array{a.uv[0], tip}) return no("where its lines end");
        if (i && a.uv[0] == t_ends[i - 1].uv[0]) return no("the order of its lines");
        to.lines.push_back({{a.place[0], a.place[1], a.place[2]}, {b.place[0], b.place[1], b.place[2]}, a.uv[0] / 65535.0f});
    }
    return true;
}

}  // namespace nxrt::games::ObeliskChamber::own_read
