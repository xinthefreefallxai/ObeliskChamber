// SPDX-License-Identifier: GPL-3.0-or-later
// What our own renderer's readers on the game's side share (ObeliskChamber_own_reader.h).
#include "ObeliskChamber_own_reader.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <volk.h>

#include <algorithm>
#include <atomic>

#include "nvn/nvn_format.h"
#include "nxrt/log.h"
#include "nxrt/memory.h"
#include "nxrt/own_reading.h"

namespace nxrt::games::ObeliskChamber::own_read {
namespace {

// Only a failed read of the game's memory: any other is a mistake of ours and must be seen.
int read_fault(const EXCEPTION_RECORD& e) {
    const bool memory = e.ExceptionCode == EXCEPTION_ACCESS_VIOLATION || e.ExceptionCode == EXCEPTION_IN_PAGE_ERROR;
    const bool read = memory && e.NumberParameters >= 2 && e.ExceptionInformation[0] == 0;
    const uint64_t at = read ? e.ExceptionInformation[1] : 0;
    return at >= mem::kAliasBase && at < mem::kKernelBase + mem::kKernelSize ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH;
}

// The arrays that say where a mesh's attributes are, checked once for all of them.
class Vertices {
public:
    Vertices(Reader& r, Addr geometry, Addr streams, uint32_t stream_count) : streams_(streams) {
        const auto counts = r.get<uint16_t>(geometry, 88);   // low byte: stream states, high byte: attribute states
        words_ = r.ptr(geometry, 72);
        states_ = r.ptr(geometry, 80);
        const uint32_t attributes = counts >> 8, stream_states = std::min<uint32_t>(counts & 0xff, stream_count);
        if (r.ok && attributes && stream_states && r.span(words_, attributes * 4) && r.span(states_, stream_states * 8) && r.span(streams_, stream_states * 16)) {
            attributes_ = attributes;
            stream_count_ = stream_states;
        }
    }
    own::Attribute operator[](unsigned location) const {
        if (location >= attributes_) return {};
        const auto word = read<uint32_t>(words_ + location * 4);
        const uint32_t stream = (word >> 8) & 31, offset = word >> 14, format = word & 0xff;   // as api_vertex.cpp packs it
        if (!format || stream >= stream_count_) return {};
        const auto state = read<std::array<uint32_t, 2>>(states_ + stream * 8);     // stride, divisor
        const auto range = read<std::array<uint64_t, 2>>(streams_ + stream * 16);   // address, bytes
        if (!range[0] || range[1] <= offset || range[0] > UINT64_MAX - range[1] || state[1]) return {};
        return {range[0] + offset, range[1] - offset, state[0], static_cast<uint32_t>(nvn::vertex_format(static_cast<int>(format)))};
    }

private:
    template <class T> static T read(Addr at) {
        T v;
        std::memcpy(&v, reinterpret_cast<const void*>(at), sizeof v);
        return v;
    }
    Addr streams_, words_ = 0, states_ = 0;
    uint32_t attributes_ = 0, stream_count_ = 0;
};
}  // namespace

static thread_local uint32_t t_faults = 0;
uint32_t faults() { return t_faults; }

// Also called where nothing may be thrown.
static void tell_fault() noexcept {
    static std::atomic<uint32_t> all{0};
    if (const uint32_t n = ++all; n <= 4 || n % 1000 == 0) own::say_quietly([&] { NXLOG_W("own", "the game gave memory back while it was read (%u times): what was being read is left out of this frame", n); });
}

bool guarded(void (*f)(void*), void* arg) {
    __try {
        f(arg);
        return true;
    } __except (read_fault(*GetExceptionInformation()->ExceptionRecord)) {
    }
    ++t_faults;
    tell_fault();
    return false;
}

own::Attribute read_attribute(Reader& r, Addr geometry, Addr streams, uint32_t stream_count, unsigned location) {
    return Vertices(r, geometry, streams, stream_count)[location];
}

// The mesh `part` of a model part's renderer object. False: a kind of mesh we do not draw yet.
bool read_geometry(Reader& r, Addr renderer, int32_t part, own::Geometry& g) {
    const Addr shape = r.ptr(renderer, 0), first = r.ptr(renderer, 56), last = r.ptr(renderer, 64);
    if (!r.ok || last <= first || (last - first) % 16 || (last - first) / 16 > 16) { r.ok = false; return false; }
    const auto streams = static_cast<uint32_t>((last - first) / 16);
    const Vertices vertices(r, shape, first, streams);
    const auto decimal = [&](unsigned location) {   // whole numbers would need shader inputs of their own
        const own::Attribute a = vertices[location];
        return nvn::vk_format_is_integer(static_cast<VkFormat>(a.format)) ? own::Attribute{} : a;
    };
    g.position = decimal(kPosition);
    g.normal = decimal(kNormal);
    g.uv = decimal(kUv);
    g.uv2 = decimal(kUv2);
    g.tangent = decimal(kTangent);
    const Addr parts = r.ptr(r.ptr(r.ptr(shape, 8), 0), 24);
    const Addr p = parts + static_cast<Addr>(part) * 56;
    if (!r.span(p, 56)) return false;
    const Addr ranges = r.ptr(p, 0), index_object = r.ptr(p, 16);
    const auto primitive = r.get<uint32_t>(p, 36), shift = r.get<uint32_t>(p, 40);
    const auto length = r.get<uint16_t>(p, 52);
    g.base_vertex = r.get<int32_t>(p, 48);
    if (!r.ok || primitive >= 15 || shift > 2 || !length) { r.ok = false; return false; }
    // The game draws from the first range's start to the last one's end, gaps included.
    const auto begin = r.get<uint32_t>(ranges, 0);
    const auto tail = r.get<std::array<uint32_t, 2>>(ranges, 8 * (length - 1u));   // byte offset, count
    const auto mode = r.get<uint32_t>(kMain + own_addresses().kPrimitiveModes, primitive * 4);
    if (!r.ok || tail[0] < begin || (tail[0] - begin) % (1u << shift)) { r.ok = false; return false; }
    g.index_size = 1u << shift;
    const uint64_t count = uint64_t{(tail[0] - begin) >> shift} + tail[1];
    if (count > INT32_MAX) { r.ok = false; return false; }
    g.index_count = static_cast<uint32_t>(count);
    const Addr indices = r.buffer(r.ptr(index_object, 8), begin + uint64_t{g.index_count} * g.index_size);
    g.index_address = indices + begin;
    g.strip = mode == NVN_DRAW_PRIMITIVE_TRIANGLE_STRIP;
    return r.ok && g.index_count && shift && g.position.address && g.position.format && (g.strip || mode == NVN_DRAW_PRIMITIVE_TRIANGLES);
}

bool read_moved_geometry(Reader& r, Addr renderer, own::Sway sway, own::Geometry& g) {
    const Addr shape = r.ptr(renderer, 0), first = r.ptr(renderer, 56), last = r.ptr(renderer, 64);
    if (!r.ok || last <= first || (last - first) % 16 || (last - first) / 16 > 16) { r.ok = false; return false; }
    const Vertices vertices(r, shape, first, static_cast<uint32_t>((last - first) / 16));
    if (!r.ok) return false;
    if (sway == own::Sway::Melted) {          // its shaders have no tangent, so the first uv has the tangent's location
        g.uv = g.uv2 = g.tangent;
        g.tangent = {};
    } else if (sway == own::Sway::Pieces) {   // two pairs of halves, one after the other in every file of the game
        const own::Attribute a = vertices[9], b = vertices[10];
        if (!a.address || b.address != a.address + 4 || b.stride != a.stride || a.format != VK_FORMAT_R16G16_SFLOAT || b.format != a.format) return false;
        g.pivot = a;
        g.pivot.format = VK_FORMAT_R32G32_UINT;
    }
    return g.uv2.address != 0;
}

Addr mesh_renderer(Reader& r, Addr model, int32_t index) { return index < 0 ? 0 : r.ptr(r.ptr(model, 576), static_cast<Addr>(index) * 8); }

// The material of a place that has a look of its own: a copy of the model's, so that one place can fade and the others stay. 0: not there.
Addr place_material(Addr owner, int32_t look, int32_t number) {
    Reader r;
    const Addr lists = r.ptr(owner, 392), lists_end = r.ptr(owner, 400), list = lists + static_cast<Addr>(look) * 24;
    if (!r.ok || number < 0 || list + 24 > lists_end) return 0;
    const Addr first = r.ptr(list, 0), last = r.ptr(list, 8), at = static_cast<Addr>(number) * 16;
    const Addr material = first + at + 16 <= last ? r.ptr(first, at) : 0;
    return r.ok ? material : 0;
}

// A mesh with a skeleton buffer bends with its bones: not drawn yet.
bool bends(Reader& r, Addr renderer) {
    const Addr skeleton = r.ptr(renderer, 32);
    return skeleton && (r.get<uint16_t>(skeleton, 8) & 1);
}

// The world matrix of a shape's own uniform block. rings: one 72-byte entry per frame in flight. 0: not readable.
Addr shape_transform(Reader& r, Addr rings, uint32_t frame) {
    const Addr at = r.buffer(r.ptr(rings, uint64_t{frame} * 72 + 8), 0x100);
    return r.span(at, 48) ? at : 0;
}

}  // namespace nxrt::games::ObeliskChamber::own_read
