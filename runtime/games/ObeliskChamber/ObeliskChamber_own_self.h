// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include "ObeliskChamber_own_reader.h"

namespace nxrt::games::ObeliskChamber::own_read {

// The slot registry belongs to the current view. A figure's weapons and
// clothing can name several models. An empty slot does not move later ones.
struct SelfShadows {
    struct Item { Addr model; uint8_t person; bool visible = false; };
    std::vector<Item> items;

    // Pass family five must be offered by the material and enabled on the
    // shape. Colour has a separate disable bit. A single hidden proxy can
    // cast for several pieces (for instance, the head under the hair).
    // What is laid over the picture, see-through or added to it, casts nothing here, whatever the switches say: a sheet of painted shade
    // over a thigh would shade the skin right under it.
    static bool enabled(Reader& r, Addr renderer) {
        const Addr material = r.ptr(renderer, 16);
        if (!material || !(r.ptr(material, 312) & 32)) return false;
        const auto blend = r.get<uint32_t>(material, 400);
        return blend < 1 || blend > 3;
    }

    void tag(const BendingMesh& b, own::CharacterMesh& mesh, own::Characters& out, bool receive) {
        mesh.person = mesh.receiver = 0;
        if (items.empty() || mesh.outline) return;
        const auto it = std::lower_bound(items.begin(), items.end(), b.model, [](const Item& i, Addr key) { return i.model < key; });
        if (it == items.end() || it->model != b.model) return;
        it->visible = true;
        if (receive) mesh.receiver = it->person;
        Reader r;
        if ((r.get<uint32_t>(r.ptr(b.model, 616), 8 * b.index) & 4) && enabled(r, b.renderer)) mesh.person = it->person;
        if (!r.ok) ++out.invalid;
    }

    static bool shown(Reader& r, Addr bits, uint16_t index) {
        return (r.get<uint32_t>(bits, (index >> 5) * 4) >> (index & 31)) & 1;
    }

    template<class Add> void hidden(own::Characters& out, Add add_shape) const {
        size_t remaining = kMaxSceneDraws;
        for (const auto& item : items) {
            if (!item.visible) continue;
            Reader r;
            const Addr model = item.model;
            const auto count = r.get<uint16_t>(model, 164);
            const Addr flags = r.ptr(model, 616), shapes = r.ptr(model, 176);
            if (!r.ok || !count || count > remaining || !r.span(flags, count * 8) || !r.span(shapes, count * 112)) {
                ++out.invalid;
                continue;
            }
            remaining -= count;
            for (int i = 0; i < count; ++i) {
                uint32_t mask;
                std::memcpy(&mask, reinterpret_cast<const void*>(flags + 8 * i), sizeof mask);
                if ((mask & 0x8004) != 0x8004) continue;
                Reader part;
                const Addr desc = part.ptr(shapes, 112 * i);
                const Addr renderer = mesh_renderer(part, model, i);
                if (!part.ok || !renderer) { ++out.invalid; continue; }
                if (!enabled(part, renderer) ||
                    !shown(part, part.ptr(model, 152), part.get<uint16_t>(desc, 82)) ||
                    !shown(part, part.ptr(model, 144), part.get<uint16_t>(desc, 84))) {
                    if (!part.ok) ++out.invalid;
                    continue;
                }
                // The hidden shapes seen so far supply one level.
                if (part.get<uint8_t>(desc, 91) != 1) ++out.multiple_levels;
                if (!part.ok || !add_shape(part, BendingMesh{model, renderer, i, 0})) { ++out.invalid; continue; }
                auto& m = out.meshes.back();
                m.person = item.person;
                m.fine_only = true;
                ++out.fine_shapes;
            }
        }
    }

    bool add(Addr module, Addr slot) {
        Reader r;
        if (r.get<uint8_t>(slot, 0) != 1 || r.get<uint8_t>(slot, 128) != 1 || (r.get<uint8_t>(slot, 1) & 1)) return r.ok;
        const auto index = r.get<uint32_t>(slot, 4);
        const Addr id = r.ptr(slot, 120), table = r.ptr(module, 32);
        const auto buckets = r.ptr(module, 40), count = r.ptr(module, 56);
        if (!r.ok || index >= 16 || !table || !buckets || buckets > kMaxSceneDraws * 2 || count > kMaxSceneDraws) return false;
        // Buckets point to the predecessor of their first entry.
        const auto bucket = id % buckets;
        Addr entry = r.ptr(table, 8 * bucket);
        for (size_t i = 0; r.ok && entry && i < count; ++i) {
            entry = r.ptr(entry, 0);
            if (!entry) break;
            const Addr hash = r.ptr(entry, 8);
            if (hash % buckets != bucket) break;
            if (hash != id || r.ptr(entry, 16) != id) continue;
            const Addr begin = r.ptr(entry, 32), end = r.ptr(entry, 40);
            if (!r.ok || end < begin || (end - begin) % 24 || (end - begin) / 24 > kMaxSceneDraws - items.size()) return false;
            if (end == begin) return true;
            if (!r.span(begin, end - begin)) return false;
            for (Addr at = begin; at < end; at += 24) {
                Addr model;
                std::memcpy(&model, reinterpret_cast<const void*>(at), sizeof model);
                if (model) items.push_back({model, static_cast<uint8_t>(index + 1)});
            }
            return true;
        }
        return false;
    }

    void read(Addr module, own::Characters& out) {
        items.clear();
        if (!module) return;
        Reader r;
        const Addr first = r.ptr(module, 8), end = r.ptr(module, 16);
        if (!r.ok || end < first || (end - first) % 160 || (end - first) / 160 > 16) {
            ++out.invalid;
            return;
        }
        for (Addr at = first; at < end; at += 160) {
            if (!add(module, at)) ++out.invalid;
        }
        std::sort(items.begin(), items.end(), [](auto a, auto b) { return a.model < b.model; });
    }
};

}  // namespace nxrt::games::ObeliskChamber::own_read
