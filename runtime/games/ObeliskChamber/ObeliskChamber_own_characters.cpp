// SPDX-License-Identifier: GPL-3.0-or-later
// [gfx] own_renderer, the game's side: character colour and outline passes and the bending meshes in the world's list.
#include "ObeliskChamber_own_bone_boxes.h"
#include "ObeliskChamber_own_lamps.h"
#include "ObeliskChamber_own_sun.h"
#include "ObeliskChamber_own_self.h"
#include "ObeliskChamber_own_streams.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>

#include "nvn/nvn_format.h"
#include "nxrt/log.h"
#include "nxrt/own_color.h"

namespace nxrt::games::ObeliskChamber::own_read {
namespace {
constexpr uint32_t kMaxBones = 1 << 20;

// A palette may serve many shapes. Copy it before the next frame can overwrite it, once per source range. A rigid
// shape's one matrix is not looked up (shared false).
bool palette(Reader& r, Addr address, uint32_t count, bool shared, own::Characters& out, own::Pose& pose) {
    if (!r.ok || !count || count > 65536) return false;
    pose.count = count;
    if (shared) {
        if (const auto i = out.palettes.find(address); i != out.palettes.end() && i->second.count == count) {
            pose.first = i->second.first;
            return true;
        }
    }
    const size_t bytes = count * sizeof(own::Bone);
    if (out.bones.size() > kMaxBones - count || !r.span(address, bytes)) return false;
    pose.first = static_cast<uint32_t>(out.bones.size());
    if (address % alignof(own::Bone)) return false;
    out.bones.resize(pose.first + count);
    std::memcpy(out.bones.data() + pose.first, reinterpret_cast<const void*>(address), bytes);
    if (shared) out.palettes[address] = {pose.first, count};
    return true;
}

// The joint location follows the mesh's texture coordinates. Distinguish it from a second UV by its unsigned integer format.
// Bodies that only throw a shadow have no normals and textures: the game's shader for them takes the joints where others have the tangent.
bool influences(Reader& r, Addr renderer, Addr shape, uint32_t count, own::CharacterMesh& mesh) {
    const Addr streams = r.ptr(renderer, 56), end = r.ptr(renderer, 64);
    if (!r.ok || end <= streams || (end - streams) % 16 || (end - streams) / 16 > 16) return false;
    const auto n = static_cast<uint32_t>((end - streams) / 16);
    auto& skin = mesh.skin;
    for (unsigned location : {4u, 5u, unsigned{kTangent}}) {
        const auto joints = read_attribute(r, shape, streams, n, location);
        const auto f = static_cast<VkFormat>(joints.format);
        if (!joints.address || !nvn::vk_format_is_integer(f) || nvn::vk_format_is_signed_int(f)) continue;
        skin.joints = joints;
        if (location == kTangent) skin.geometry.normal = skin.geometry.uv = skin.geometry.uv2 = {};   // the weights are in the uv's place
        if (count == 1) return true;
        mesh.weight_location = static_cast<uint8_t>(location + 1);
        skin.weights = read_attribute(r, shape, streams, n, location + 1);
        return skin.weights.address && skin.weights.format && !nvn::vk_format_is_integer(static_cast<VkFormat>(skin.weights.format));
    }
    return false;
}

bool read_accents(Reader& r, Addr renderer, own::CharacterMesh& m, bool hair) {
    // Red controls extrusion, alpha pushes the back face away from the eye. With a second UV,
    // weights can occupy location 6 instead. In that case use the shader's default edge.
    if (!hair) m.outline = true;
    if (!hair && (m.weight_location == 6 || m.skin.edge.address)) return true;
    const Addr shape = r.ptr(renderer, 0);
    const Addr streams = r.ptr(renderer, 56), end = r.ptr(renderer, 64);
    if (!r.ok || end <= streams || (end - streams) % 16 || end - streams > 16 * 16) return false;
    const auto n = static_cast<uint32_t>((end - streams) / 16);
    const auto decimal = [&](uint32_t location) {
        const auto a = read_attribute(r, shape, streams, n, location);
        return nvn::vk_format_is_integer(static_cast<VkFormat>(a.format)) ? own::Attribute{} : a;
    };
    if (m.weight_location != 6) m.skin.edge = decimal(6);
    // Hair uses the two middle edge channels for dyes, and a separate UV for its highlights.
    if (hair) m.skin.geometry.uv2 = decimal(7);
    return r.ok;
}

thread_local VertexBoxes boxes;

bool read_part(Reader& r, const BendingMesh& mesh, own::Characters& out, own::CharacterMesh& m, bool shadow) {
    const Addr shape = r.ptr(mesh.renderer, 0), data = r.ptr(shape, 8);
    if (mesh.part < 0 || mesh.part >= r.get<uint8_t>(r.ptr(data, 0), 91) || !(r.get<uint8_t>(data, 8) & 1)) return false;
    if (!read_geometry(r, mesh.renderer, mesh.part, m.skin.geometry)) return false;
    {
        Reader box;
        const auto b = box.get<own::Bounds>(box.ptr(box.ptr(data, 0), 56), 0);
        if (box.ok && b.extent[0] >= 0 && b.extent[1] >= 0 && b.extent[2] >= 0) m.bounds = b;
    }
    const Addr material = r.ptr(mesh.renderer, 16);
    m.pose.material = short_id(material);
    const Addr transform = shape_transform(r, r.ptr(data, 32), r.get<uint32_t>(shape, 96));
    m.pose.influences = r.get<uint32_t>(transform, 48);
    if (!r.ok || m.pose.influences > 4) return false;
    if (!m.pose.influences) {
        if (!palette(r, transform, 1, false, out, m.pose)) return false;
        m.id = data;
    } else {
        const Addr storage = r.ptr(mesh.renderer, 32);
        if (!storage || !(r.get<uint16_t>(storage, 8) & 1) || !influences(r, mesh.renderer, shape, m.pose.influences, m)) return false;
        // Slot 2 uses the current selector at +600. Slot 3 uses +604 for the previous pose in this same ring.
        const auto [rings, bytes] = r.get<std::array<Addr, 2>>(storage, 64);
        const auto current = r.get<uint32_t>(mesh.model, 600);
        if (!r.ok || current >= 3 || !bytes || bytes % sizeof(own::Bone) || bytes > 65536 * sizeof(own::Bone)) return false;
        const Addr address = r.buffer(r.ptr(rings, current * 72 + 8), bytes);
        if (!palette(r, address, static_cast<uint32_t>(bytes / sizeof(own::Bone)), true, out, m.pose)) return false;
        m.id = rings;                                             // the skeleton's: its other parts have the same
        m.bounds = boxes.of(m.skin.geometry.position);            // the asset's box is in the space of one joint, and the palette takes the vertices' own
    }
    m.material_index = own_material(material, out.materials, &out.colors);
    // The geometry and palette are valid even when the material was being replaced.
    // Preserve the address-derived pose tint and skip material-specific attributes.
    if (m.material_index >= out.colors.size()) {
        m.material_index = own::kNoMaterial;
        return true;
    }
    if (shadow) return true;  // no height gradient or hair dye weights in a depth draw
    const auto& colors = out.colors[m.material_index];
    using Kind = own::CharacterColors::Kind;
    if ((colors.kind == Kind::Cloth || colors.kind == Kind::Skin) && colors.detail[2] > 0) {
        const auto axis = r.get<own::Bone>(transform, 0);
        const float x = axis.row[0][1], y = axis.row[1][1], z = axis.row[2][1];
        m.height_scale = std::sqrt(x * x + y * y + z * z);
    }
    if (colors.kind == Kind::Hair)
        return read_accents(r, mesh.renderer, m, true);
    m.line = colors.line;
    if (colors.kind != Kind::Plain) {    // nails, and the parts between which there are lines
        auto accents = m;
        Reader own;                      // without them the mesh is still whole
        if (read_accents(own, mesh.renderer, accents, false)) m.skin.edge = accents.skin.edge;
    }
    return true;
}

// A crowd can need several reallocations of each array while the hook is
// copying it. Remember only counts, never guest pointers, across frames.
struct Capacity {
    size_t bones = 0, meshes = 0, materials = 0, palettes = 0;
};
thread_local Capacity previous;

bool read_mesh(Reader& r, const BendingMesh& mesh, own::Characters& out, bool shadow = false) {
    if (!out.meshes.capacity()) {
        out.bones.reserve(std::max<size_t>(4096, previous.bones + 128));
        out.meshes.reserve(std::max<size_t>(192, previous.meshes + 8));
        out.materials.reserve(std::max<size_t>(128, previous.materials + 8));
        out.colors.reserve(std::max<size_t>(128, previous.materials + 8));
        out.palettes.reserve(std::max<size_t>(96, previous.palettes + 8));
    }
    if (read_part(r, mesh, out, out.meshes.emplace_back(), shadow)) return true;
    out.meshes.pop_back();
    return false;
}

// A view shares one owner across its depth, colour, outline and transparent nodes. Only colour contributes
// surfaces. The mask and depth passes would repeat them. Use depth as a fallback for a view with no colour task.
struct View {
    Addr owner = 0;
    bool depth = false, color = false, transparent = false;
    bool outline[2] = {};
};

// Follow the order of the game's own mask list. Reuse a body when there
// is one. On the map the switch can hide every colour layer at once.
struct FigureList {
    struct Entry {
        Addr model;
        int32_t index, part;
        auto operator<=>(const Entry&) const = default;
    };
    struct Body { Entry entry; uint32_t mesh; };
    std::vector<Entry> selected;
    std::vector<Body> body;

    static uint8_t side(const own::Characters& out, const own::CharacterMesh& m) {
        if (m.material_index >= out.colors.size()) return 0;
        const float pattern = out.colors[m.material_index].rim[0];
        if (!(pattern >= 0 && pattern < 16777216)) return 0;
        const unsigned p = static_cast<unsigned>(pattern) & 7u;
        return p <= 5 ? static_cast<uint8_t>(p) : 0;
    }

    void finish(own::Characters& out) {
        const bool map = out.figures.mode == 2;
        // A body in view is tinted by its own side, also when the mask has no row at all.
        if (out.figures.mode == 1) {
            for (const Body& b : body) {
                auto& m = out.meshes[b.mesh];
                m.visible_side = side(out, m);
            }
        }
        if (selected.empty()) return;
        std::sort(body.begin(), body.end(), [](auto& a, auto& b) { return a.entry < b.entry; });
        for (const Entry& e : selected) {
            const auto it = std::lower_bound(body.begin(), body.end(), e, [](const Body& b, auto key) { return b.entry < key; });
            const bool match = it != body.end() && it->entry == e;
            if (!match) {
                Reader r;
                const Addr renderer = mesh_renderer(r, e.model, e.index);
                if (!r.ok || !renderer || !read_mesh(r, {e.model, renderer, e.index, e.part}, out)) {
                    ++out.invalid;
                    continue;
                }
            }
            auto& m = match ? out.meshes[it->mesh] : out.meshes.back();
            const auto p = side(out, m);
            if (!map && !p) {
                if (!match) out.meshes.pop_back();
                continue;
            }
            m.figure = p | (map ? 64u : 0u);
            m.figure_order = ++out.mask_rows;
            if (!match) {
                m.mask_only = true;
                ++out.mask_shapes;
            }
        }
    }
};

// The see-through parts that have a row for the depth besides the one for their colour. The game draws those into the depth first. The row can
// come before or after the other.
struct DepthFirst {
    std::vector<FigureList::Entry> rows;
    std::vector<FigureList::Body> body;

    void finish(own::Characters& out) {
        std::sort(rows.begin(), rows.end());
        for (const auto& b : body) out.meshes[b.mesh].depth_first = std::binary_search(rows.begin(), rows.end(), b.entry);
    }
};

struct Layers {
    SelfShadows* self = nullptr;
    uint32_t mask = UINT32_MAX;
    bool map = false;              // the mask is the world map's, which leaves out see-through parts
    DepthFirst* first = nullptr;   // set with a list of see-through parts
    FigureList* figures = nullptr;
    uint32_t depth = UINT32_MAX;
    std::array<uint32_t, 2> outline = {UINT32_MAX, UINT32_MAX};
    std::array<uint8_t, 256> flags = {};  // by layer: enabled colour passes, 4: see-through parts for the depth

    bool read(Reader& r, Addr task, bool blend) {
        return read(r, task, 8, blend ? 2 : 1);
    }
    bool read(Reader& r, Addr task, uint32_t list, uint8_t flag) {
        const Addr begin = r.ptr(task, list), end = r.ptr(task, list + 8);
        if (!r.ok || end < begin || (end - begin) % 4 || end - begin > flags.size() * 4) return false;
        for (Addr at = begin; at < end; at += 4) {
            const auto id = r.get<uint32_t>(at, 0);
            if (!r.ok || id >= flags.size()) return false;
            flags[id] |= flag;
        }
        return true;
    }
};

// The frame's registry maps layer names to draw list indices.
uint32_t layer_index(Addr name, size_t length) {
    Reader r;
    const Addr registry = kMain + own_addresses().kLayerNames;
    const Addr begin = r.ptr(registry, 0), end = r.ptr(registry, 8);
    if (!r.ok || end <= begin || (end - begin) % 24 || end - begin > 256 * 24 || !r.span(begin, end - begin) || !r.span(name, length)) return UINT32_MAX;
    for (Addr at = begin; at != end; at += 24) {
        const auto tag = r.get<uint8_t>(at, 0);
        if ((tag & 1 ? r.ptr(at, 8) : tag >> 1) != length) continue;
        const Addr text = tag & 1 ? r.ptr(at, 16) : at + 1;
        if (r.span(text, length) && !std::memcmp(reinterpret_cast<const void*>(text), reinterpret_cast<const void*>(name), length))
            return static_cast<uint32_t>((at - begin) / 24);
    }
    return UINT32_MAX;
}

// A part's outline usually follows its colour row. It has the same pose, material and streams, plus the edge attribute.
bool add_part(Reader& r, const BendingMesh& mesh, bool outline, BendingMesh& last, own::Characters& out) {
    if (outline && last.renderer == mesh.renderer && last.model == mesh.model && last.part == mesh.part) {
        auto copy = out.meshes.back();
        if (!read_accents(r, mesh.renderer, copy, false)) return false;
        out.meshes.push_back(copy);
        return true;
    }
    if (!read_mesh(r, mesh, out)) return false;
    last = mesh;
    if (outline && !read_accents(r, mesh.renderer, out.meshes.back(), false)) {
        out.meshes.pop_back();
        last = {};
        return false;
    }
    return true;
}

void unsupported(own::Characters& out, Addr type) {
    ++out.unsupported;
    auto& types = out.unknown_types;
    if (types.size() < 16 && std::find(types.begin(), types.end(), type) == types.end()) types.push_back(type);
}

// Shadow membership comes from the light's lists, including figures the
// camera cannot see. Keep the scratch allocation, never a pose across frames.
struct SunShape {
    Addr model, renderer;
    int32_t part;
    uint32_t index, next;
};
thread_local std::vector<SunShape> shapes;
// One linked bucket per group of renderers. Indices are one-based, so
// clearing the heads between views needs no allocation in the guest read.
thread_local std::array<uint32_t, 512> heads;
thread_local std::vector<Addr> seen_models;

void remember(Addr model, own::Characters& out) {
    if (!out.actor_pass || !out.sun_lists || (!seen_models.empty() && seen_models.back() == model)) return;
    seen_models.push_back(model);
}

void count_missing(own::Characters& out) {
    if (!out.actor_pass || !out.sun_lists || seen_models.empty()) return;
    std::sort(seen_models.begin(), seen_models.end());
    const auto end = std::unique(seen_models.begin(), seen_models.end());
    // After the last cascade the lookup links are no longer needed.
    std::sort(shapes.begin(), shapes.end(), [](const auto& a, const auto& b) { return a.model < b.model; });
    auto shape = shapes.begin();
    for (auto at = seen_models.begin(); at != end; ++at) {
        while (shape != shapes.end() && shape->model < *at) ++shape;
        if (shape != shapes.end() && shape->model == *at) continue;
        if (!out.without_shape++) out.missing_example = short_id(*at);
    }
}

struct Callback { Addr table, model; int32_t index, layer, part, alternate; };

void selected(Addr at, const Layers& layers, bool mask, bool blend, bool outline, BendingMesh& last, own::Characters& out) {
    SelfShadows* const self = layers.self;
    FigureList* const figures = layers.figures;
    ++out.objects;
    Reader r;
    const Addr callback = r.ptr(at, 32);
    const auto c = r.get<Callback>(callback, 0);
    if (r.ok && c.table == kMain + own_addresses().kMeshTable) {
        const auto part = c.part >= 0 ? c.part : c.alternate;
        if (mask) {
            figures->selected.push_back({c.model, c.index, part});
            return;
        }
        const Addr renderer = mesh_renderer(r, c.model, c.index);
        if (r.ok && renderer && add_part(r, {c.model, renderer, c.index, part}, outline, last, out)) {
            auto& mesh = out.meshes.back();
            mesh.blended = blend;
            if (self) {
                const bool receive = !outline && mesh.material_index < out.colors.size() && own_receives_self(r.ptr(renderer, 16));
                self->tag({c.model, renderer, c.index, 0}, mesh, out, receive);
            }
            if (figures && !outline)
                figures->body.push_back({{c.model, c.index, part}, uint32_t(out.meshes.size() - 1)});
            remember(c.model, out);
            if (blend) {
                const float depth = r.get<float>(at, 52);
                mesh.depth = std::isfinite(depth) ? depth : 0;
                if (layers.first && !outline) layers.first->body.push_back({{c.model, c.index, part}, uint32_t(out.meshes.size() - 1)});
            }
            return;
        }
    }
    if (r.ok) unsupported(out, c.table);
    else ++out.invalid;
}

// A row for the depth alone names the part. Nothing else of it is read. One that cannot be read leaves the part as most are.
void depth_first(Addr at, DepthFirst& first) {
    Reader r;
    const auto c = r.get<Callback>(r.ptr(at, 32), 0);
    if (r.ok && c.table == kMain + own_addresses().kMeshTable) first.rows.push_back({c.model, c.index, c.part >= 0 ? c.part : c.alternate});
}

inline void row(Addr at, const Layers& layers, BendingMesh& last, own::Characters& out) {
    // The caller checked the entire page or the single extra row.
    std::array<uint32_t, 2> filter;
    std::memcpy(filter.data(), reinterpret_cast<const void*>(at + 60), sizeof filter);
    const auto [layer, flags] = filter;
    if (layer >= layers.flags.size()) return;
    const bool blend = flags & 4;
    const bool outline = layers.outline[blend] == layer;
    if (blend && layers.first && layers.flags[layer] & 4) depth_first(at, *layers.first);
    const bool mask = layer == layers.mask && !(blend && layers.map);
    if (mask || outline || (layers.flags[layer] & (blend ? 2 : 1)) || (layer == layers.depth && !(flags & 0x14)))
        selected(at, layers, mask, blend, outline, last, out);
}

bool read_list(Reader& r, const View& view, own::Characters& out, SelfShadows* self) {
    const Addr list = r.ptr(view.owner, 24);
    Layers layers;
    layers.self = self;
    if (out.figures.strength > 0) {
        const bool map = out.figures.mode == 2;
        layers.map = map;
        layers.mask = map ? layer_index(kMain + own_addresses().kMapMask, 20) : layer_index(kMain + own_addresses().kMask, 9);
        if (layers.mask == UINT32_MAX) ++out.invalid;
        if (layers.mask != UINT32_MAX || out.figures.mode == 1) {
            thread_local FigureList figures;
            figures.body.clear();
            figures.selected.clear();
            layers.figures = &figures;
        }
    }
    BendingMesh last;
    if (view.color) {
        if (!layers.read(r, r.ptr(view.owner, 64), false)) return false;
    } else if (view.depth) layers.depth = r.get<uint32_t>(view.owner, 40);
    if (view.transparent) {
        const Addr task = r.ptr(view.owner, 72);
        if (!layers.read(r, task, true)) return false;
        thread_local DepthFirst first;
        first.rows.clear();
        first.body.clear();
        Reader list;
        layers.first = &first;
        if (!layers.read(list, task, 32, 4)) ++out.invalid;
    }
    for (unsigned i = 0; i < 2; ++i) {
        if (!view.outline[i]) continue;
        layers.outline[i] = i ? layer_index(kMain + own_addresses().kTransparentOutline, 23) : layer_index(kMain + own_addresses().kOutline, 12);
        if (layers.outline[i] == UINT32_MAX) ++out.invalid;
    }
    const auto count = r.get<uint32_t>(list, 72);
    const Addr first = r.ptr(list, 24), end = r.ptr(list, 32);
    if (!r.ok || count > kMaxRows || end < first || (end - first) % 8 || (end - first) / 8 > kMaxRows - count) return false;
    if (count) {
        const Addr pages = r.ptr(r.ptr(list, 0), 0);
        for (uint32_t i = 0; i < count; i += 256) {
            const Addr page = r.ptr(pages, 24 * (i / 256));
            const auto n = std::min(256u, count - i);
            if (!r.span(page, n * 80)) return false;
            for (uint32_t j = 0; j < n; ++j) row(page + j * 80, layers, last, out);
        }
    }
    if (first != end && !r.span(first, end - first)) return false;
    for (Addr at = first; at < end; at += 8) {
        const Addr extra = r.ptr(at, 0);
        if (!r.span(extra, 80)) return false;
        row(extra, layers, last, out);
    }
    if (layers.first) layers.first->finish(out);
    if (layers.figures) layers.figures->finish(out);
    return true;
}

// The scene block for characters is written later in the graph than our
// depth hook. Resolve its settings from this view, including the individual
// fallbacks from character shade to the world's shadow colour.
using LightIssue = own::Characters::LightIssue;
LightIssue read_character_light(Addr inputs, Addr groups, Addr main, own::Characters& out) {
    Reader r;
    const Addr model = r.ptr(groups, 216), scene = r.ptr(groups, 224), shadow = r.ptr(groups, 16);
    const auto primaries = r.get<uint32_t>(r.ptr(r.ptr(inputs, 96), 0), 0x33b8);
    if (r.ptr(model, 0) != kMain + own_addresses().kCharaSetting || r.ptr(scene, 0) != kMain + own_addresses().kCharaSceneSetting ||
        r.ptr(shadow, 0) != kMain + own_addresses().kShadowColor || !r.ok || primaries > 16) return LightIssue::Blocks;
    const auto& matrix = primaries == 5 || primaries == 6 ? own::kP3ToBt2020 :
                         primaries == 3 || primaries == 4 ? own::kBt709ToBt2020 : own::kNoChange;
    const auto has = [&](Addr p, unsigned flag) { return r.get<uint8_t>(p, flag) != 0; };
    const auto value = [&](Addr p, unsigned flag) {
        return r.get<float>(p, has(p, flag) ? flag - 4 : flag + 32);
    };
    const auto mode = [&](unsigned flag) { return r.get<uint32_t>(scene, has(scene, flag) ? flag - 4 : flag + 32); };
    const auto on = [&](Addr p, unsigned flag) { return r.get<uint8_t>(p, has(p, flag) ? flag - 1 : flag + 30) & 1; };
    const auto rgb = [&](Addr p, unsigned flag) {
        return r.get<std::array<float, 3>>(p, has(p, flag) ? flag - 16 : flag + 48);
    };
    const auto exposure = [&](float stops) {
        if (!(std::abs(stops) <= 32)) r.ok = false;
        return r.ok ? std::exp2(stops) : 0.0f;
    };

    own::CharacterLight l;
    const auto key = mode(96), actor = mode(784);
    if (!r.ok) return LightIssue::Blocks;
    if (key > 2 || actor > 4) {
        out.main_mode = key;
        out.actor_mode = actor;
        return LightIssue::Modes;
    }
    const auto ray = r.get<std::array<float, 3>>(main, 0);
    const float weight = r.get<float>(main, 84);
    if (!r.ok || !(weight >= 0 && weight <= 1)) return LightIssue::Values;
    for (unsigned i = 0; i < 3; ++i) l.main[i] = l.key[i] = -ray[i];
    constexpr float radians = 0.01745329252f;
    const float altitude = radians * value(model, 728);
    if (on(model, 650) && -ray[1] > std::sin(altitude)) {
        const float length = std::hypot(ray[0], ray[2]);
        if (length > 0) {
            const float scale = std::cos(altitude) / length;
            l.main = {-ray[0] * scale, std::sin(altitude), -ray[2] * scale, 0};
        }
    }
    l.main[3] = static_cast<float>(on(model, 802));
    if (key) {
        // Relative mode rotates the original ray, before the altitude limit.
        const float pitch = value(scene, key == 1 ? 464 : 624);
        const float turn = value(scene, key == 1 ? 544 : 704);
        if (key == 2 || pitch != 0 || turn != 0) {
            const float a = key == 1 ? std::asin(std::clamp(ray[1], -1.0f, 1.0f)) + pitch * radians : -pitch * radians;
            const float b = key == 1 ? std::atan2(ray[0], ray[2]) + turn * radians : -turn * radians;
            l.key = {-std::sin(b) * std::cos(a), -std::sin(a), -std::cos(b) * std::cos(a), 0};
        }
        l.key[3] = key == 1 && on(scene, 386) ? 1.0f : 0.0f;
        const auto tint = rgb(scene, 288);
        const float gain = exposure(value(scene, 176));
        l.key_color = {gain * tint[0], gain * tint[1], gain * tint[2], static_cast<float>(key)};
    }
    l.scales = {exposure(value(model, 176)), value(model, 96), value(model, 416), exposure(value(scene, 2824))};
    const auto offset = rgb(scene, 1184);
    // Display paper white is relative to the 3D scene. Keep an invalid setting local to the glint and skill flash.
    Reader display;
    const float unit = display.get<float>(kMain, own_addresses().kDisplayBase);
    const float white = display.get<float>(kMain, own_addresses().kDisplayWhite);
    const float ratio = display.ok && unit > 0 ? white / unit : 0;
    l.offset = {offset[0], offset[1], ratio > 0 && std::isfinite(ratio) ? ratio : 1.0f, weight};
    const auto color = own::turned(matrix, rgb(scene, 976));
    float power = value(scene, 864) * value(scene, 1080) * 0.01f;
    constexpr float pi = 3.14159265f;
    if (actor == 1) power /= 4 * pi;
    if (actor == 2) power /= pi;
    if (!actor) power = 0;
    l.actor = {power * color[0], power * color[1], power * color[2], static_cast<float>(actor)};
    l.rim = {exposure(value(scene, 1288)), value(scene, 1368), value(scene, 1528), value(scene, 1448)};

    const auto setting = [&](unsigned flag, unsigned fallback) {
        return has(scene, flag) ? value(scene, flag) : value(shadow, fallback);
    };
    const auto tint = [&](unsigned flag, unsigned fallback, float intensity, float rate) {
        auto c = has(scene, flag) ? rgb(scene, flag) : rgb(shadow, fallback);
        c = figure_shade_tint(primaries, c);
        return own::CharacterLight::Row{c[0] * intensity, c[1] * intensity, c[2] * intensity, rate};
    };
    l.near_color = tint(2112, 352, setting(1840, 248), setting(1760, 456));
    const bool far = on(shadow, 530);
    l.far_color = far ? tint(2400, 720, setting(2296, 608), setting(2216, 824)) : l.near_color;
    const float start = value(shadow, 904), end = value(shadow, 984);
    l.distance = {start, 1.0f / std::max(end - start, 0.001f), far ? value(shadow, 1064) : 1.0f, value(model, 256)};
    l.shade = {setting(2000, 168), value(scene, 1920), static_cast<float>(on(shadow, 90)), 1};
    l.lamps = {value(scene, 2504), value(scene, 2584), value(scene, 2664), value(scene, 2744)};
    if (!r.ok) return LightIssue::Values;
    if (!(l.distance[2] > 0 && l.distance[2] <= 64)) return LightIssue::ShadePower;
    for (auto x : std::bit_cast<std::array<float, sizeof(l) / sizeof(float)>>(l))
        if (!(std::abs(x) <= 1e8f)) return LightIssue::Values;
    out.light = l;
    return LightIssue::None;
}

// The character uniform upload runs after this depth hook. Its row 34.y comes from
// the character settings group of the graph argument, with the same override as the
// other scene controls. Slot 1 is already current, including its sun weight and time.
// A separate reader keeps a damaged optional pass from losing the figure.
bool figure_style(Addr groups, own::FigureStyle& output) {
    Reader r;
    const Addr p = r.ptr(groups, 232);
    if (!p) return r.ok;
    if (r.ptr(p, 0) != kMain + own_addresses().kSilhouette) return false;
    const auto field = [&](unsigned flag) { return r.get<uint8_t>(p, flag) ? flag - 4 : flag + 32; };
    const auto scalar = [&](unsigned flag) { return r.get<float>(p, field(flag)); };
    own::FigureStyle style;
    style.strength = scalar(2184);
    if (!r.ok || !std::isfinite(style.strength)) return false;
    if (style.strength <= 0) return true;
    style.mode = r.get<uint32_t>(p, field(2344));
    style.scale = scalar(2264);
    const float base = r.get<float>(kMain, own_addresses().kDisplayBase), standard = r.get<float>(kMain, own_addresses().kDisplayStandard);
    if (!r.ok || style.mode > 2 || !std::isfinite(style.scale) || !(base > 0 && standard > 0)) return false;
    const float unit = standard / base;
    // Settings alternate fill and line. Only these opacities are authored
    // with a gamma curve. The global strength limits the fill separately.
    for (unsigned i = 0; i < 10; ++i) {
        const unsigned flag = 128 + 208 * i;
        const auto rgb = r.get<std::array<float, 3>>(p, r.get<uint8_t>(p, flag) ? flag - 16 : flag + 48);
        auto& color = (i & 1 ? style.line : style.fill)[i / 2];
        for (unsigned j = 0; j < 3; ++j) color[j] = rgb[j] * unit;
        const float opacity = scalar(flag + 104);
        if (!r.ok || !(opacity >= 0 && opacity <= 1) || !std::isfinite(color[0] + color[1] + color[2])) return false;
        color[3] = std::pow(opacity, 2.2f);
    }
    output = style;
    return true;
}

void settings(Addr task, Addr inputs, own::Characters& out) {
    out.light_issue = LightIssue::View;
    Reader r;
    if (r.ptr(task, 56) != inputs || r.ptr(task, 64) != inputs + 24) return;
    const Addr arg = r.ptr(task, 80);
    const Addr groups = r.ptr(r.ptr(arg, 0), 8), group = r.ptr(groups, 216);
    if (!r.ok || r.ptr(group, 0) != kMain + own_addresses().kCharaSetting) return;
    const float strength = r.get<float>(group, r.get<uint8_t>(group, 336) ? 332 : 368);
    const auto uniform = [&](uint32_t offset, Addr size) -> Addr {
        const Addr holder = r.ptr(inputs, offset);
        if (!r.ok || r.ptr(holder, 0) != kMain + own_addresses().kBufferHolder) return 0;
        const Addr ring = r.ptr(holder, 40);
        const auto side = r.get<uint32_t>(ring, 16);
        if (!r.ok || side > 1) return 0;
        const auto [block, bytes] = r.get<std::array<Addr, 2>>(ring, 24 + 16 * side);
        return r.ok && bytes == size ? block : 0;
    };
    const Addr block = uniform(8, 0x130);
    if (!block) return;
    const float weight = r.get<float>(block, 80), time = r.get<float>(block, 40);
    if (!r.ok || !(strength >= 0 && strength <= 1 && weight >= 0 && weight <= 1) || !std::isfinite(time)) return;
    out.shadow_strength = strength;
    out.sun_weight = weight;
    out.time = time;
    out.has_settings = true;
    if (!figure_style(groups, out.figures)) ++out.invalid;
    out.light_issue = read_character_light(inputs, groups, block, out);

    // Depth's third input is the same scene ring that the character rim pass
    // binds at slot 9. Its first number selects half or full rim brightness.
    // It also says that the view is close to people, where no unit turns grey.
    const Addr options = uniform(16, 256);
    if (!options) return;
    const float half = r.get<float>(options, 0);
    if (r.ok && std::isfinite(half)) {
        out.rim_gain = half > 0.5f ? 0.35f : 0.7f;
        out.fading_lines = std::clamp(half, 0.0f, 1.0f);
        out.acted_share = 1.0f - out.fading_lines;
    }
}

// Noise for the dissolving costume and tint for the dark ramp are shared by
// the view. The scene-buffer task owns both registrations and samplers.
uint64_t scene_texture(Addr owner, unsigned offset, unsigned sampler_offset) {
    Reader r;
    const Addr task = r.ptr(owner, 120);
    if (!r.ok || r.ptr(task, 0) != r.ptr(owner, 0)) return 0;
    const Addr texture = r.ptr(task, offset);
    const auto id = r.get<uint32_t>(task, offset + 8), sampler = r.get<uint32_t>(task, sampler_offset);
    const auto h = r.get<nvn::be::GuestHeader>(texture, 0);
    if (!r.ok || id > 0xfffff || sampler > 0xfff || h.magic != nvn::be::kGuestMagic ||
        h.kind != static_cast<uint32_t>(nvn::be::Texture::kKind) || !h.host) return 0;
    const uint64_t handle = nvn::be::make_texture_handle(id, sampler) |
                            (uint64_t{own::texture_tag(reinterpret_cast<uint64_t>(h.host))} << 32);
    if (own_texture_seen) own_texture_seen(handle, texture);
    return handle;
}

// The depth pass saves the graph dispatcher's x21 at sp+72, 32 bytes before the arguments at sp+104.
// Match the view by the scene uniform holder. Character depth and colour draw the same opaque meshes.
bool read_characters(Addr task, Addr inputs, own::Characters& out, bool self_shadows) {
    Reader r;
    if (task < 32 || inputs < 88 || r.ptr(inputs - 88, 0) != kMain + own_addresses().kDepthTable) return false;
    const Addr graph = r.ptr(task - 32, 0);
    const Addr first = r.ptr(graph, 48), end = r.ptr(graph, 56);
    if (!r.ok || end <= first || (end - first) % 8 || end - first > 192 * 8 || !r.span(first, end - first)) return false;
    const Addr scene = r.ptr(inputs, 0);
    std::array<View, 8> views = {};    // the character passes of this view
    size_t count = 0;
    bool found = false;
    Addr module = 0;
    for (Addr at = first; at < end; at += 8) {
        const Addr node = r.ptr(at, 0);
        if (!r.ok) return false;
        if (node == inputs - 88) found = true;
        Reader item;
        const Addr table = item.ptr(node, 0);
        if (!item.ok) { ++out.invalid; continue; }
        if (self_shadows && table == kMain + own_addresses().kSelfShadowNode) {
            if ((item.get<uint8_t>(node, 84) & 1) && item.ptr(node, 368) == node + 336 &&
                item.ptr(node, 336) == kMain + own_addresses().kSelfShadowClosure && item.ptr(item.ptr(node, 344), 40) == item.ptr(task, 8) && item.ok)
                module = item.ptr(node, 352);
            if (!item.ok) ++out.invalid;
            continue;
        }
        if (table != kMain + own_addresses().kCharaDepthTable && table != kMain + own_addresses().kColorTable && table != kMain + own_addresses().kTransparentTable && table != kMain + own_addresses().kOutlineTable) continue;
        const bool active = (item.get<uint8_t>(node, 84) & 1) && item.ptr(node, 88) == scene;
        if (!item.ok) { ++out.invalid; continue; }
        if (!active) continue;
        const unsigned offset = table == kMain + own_addresses().kCharaDepthTable ? 176 : table == kMain + own_addresses().kOutlineTable ? 192 : 256;
        const Addr closure = item.ptr(node, offset + 32);
        if (!item.ok || closure != node + offset) { ++out.invalid; continue; }
        const Addr type = item.ptr(closure, 0), owner = item.ptr(closure, 8);
        if (!item.ok || !owner) { ++out.invalid; continue; }
        size_t i = 0;
        while (i < count && views[i].owner != owner) ++i;
        if (i == views.size()) { unsupported(out, type); continue; }
        if (table == kMain + own_addresses().kCharaDepthTable && type == kMain + own_addresses().kCharaDepthClosure) views[i].depth = true;
        else if (table == kMain + own_addresses().kColorTable && type == kMain + own_addresses().kColorClosure) views[i].color = true;
        else if (table == kMain + own_addresses().kTransparentTable && type == kMain + own_addresses().kTransparentClosure) views[i].transparent = true;
        else if (table == kMain + own_addresses().kOutlineTable && (type == kMain + own_addresses().kOutlineClosure || type == kMain + own_addresses().kTransparentOutlineClosure))
            views[i].outline[type == kMain + own_addresses().kTransparentOutlineClosure] = true;
        else { unsupported(out, type); continue; }
        if (i == count) views[count++].owner = owner;
    }
    if (!r.ok || !found) return false;
    if (count) settings(task, inputs, out);
    SelfShadows* self = nullptr;
    if (module && count) {
        thread_local SelfShadows owners;
        owners.read(module, out);
        if (!owners.items.empty()) self = &owners;
    }
    for (size_t i = 0; i < count; ++i) {
        Reader list;
        // A partly unreadable shadow list may still have populated the material cache.
        const size_t start = i == 0 ? std::min<size_t>(out.first_sun_color, out.colors.size()) : out.colors.size();
        if (!read_list(list, views[i], out, self)) ++out.invalid;
        if (!out.shade_tint && out.colors.size() > start) out.shade_tint = scene_texture(views[i].owner, 40, 192);
        for (size_t j = start; !out.cloth_grain && j < out.colors.size(); ++j) {
            if (out.colors[j].features & own::CharacterColors::Woven) {
                out.cloth_grain = scene_texture(views[i].owner, 8, 192);
                break;
            }
        }
        for (size_t j = start; !out.dissolve_noise && j < out.colors.size(); ++j) {
            if (out.colors[j].features & own::CharacterColors::Dissolve) {
                out.dissolve_noise = scene_texture(views[i].owner, 24, 320);
                break;
            }
        }
    }
    if (self) self->hidden(out, [&](Reader& part, const BendingMesh& b) { return read_mesh(part, b, out, true); });
    return true;
}
}  // namespace

// The world and character sun passes share the list owner but have their
// own enable flags and map counts. An owner can allocate more than it draws.
CharacterSun own_character_sun(Addr task, Addr owner, uint32_t count, own::Characters& out) {
    shapes.clear();
    heads.fill(0);
    seen_models.clear();
    out.first_sun_color = static_cast<uint32_t>(out.colors.size());
    const auto failed = [&]() -> CharacterSun {
        ++out.invalid;
        out.sun_unreadable = true;
        out.sun_lists = false;
        return {};
    };
    Reader r;
    if (task < 32) return failed();
    const Addr graph = r.ptr(task - 32, 0);
    const Addr first = r.ptr(graph, 48), end = r.ptr(graph, 56);
    if (!r.ok || end <= first || (end - first) % 8 || end - first > 192 * 8 || !r.span(first, end - first)) return failed();
    bool incomplete = false;
    for (Addr at = first; at != end; at += 8) {
        Reader item;
        const Addr node = item.ptr(at, 0);
        const Addr type = item.ptr(node, 0);
        if (!item.ok) { incomplete = true; continue; }
        if (type != kMain + own_addresses().kCharaShadowNode) continue;
        const bool enabled = item.get<uint8_t>(node, 84) & 1;
        if (!item.ok) { incomplete = true; continue; }
        if (!enabled) continue;
        const Addr closure = item.ptr(node, 288);
        if (!item.ok || closure != node + 256 || item.ptr(closure, 0) != kMain + own_addresses().kCharaShadowClosure ||
            item.ptr(closure, 8) != owner) {
            // There may be a second view. Keep looking for our owner.
            incomplete = true;
            continue;
        }
        const auto maps = item.get<uint32_t>(node, 152), layer = item.get<uint32_t>(owner, 140);
        if (!item.ok || maps > count || layer >= 256) return failed();
        out.sun_lists = true;
        return {layer, maps};
    }
    if (incomplete) return failed();
    // The camera has sun maps but characters were switched off for them.
    out.sun_lists = true;
    return {};
}

bool own_sun_shape(Reader& r, const BendingMesh& b, uint32_t cascade, int32_t pass, bool scenery, own::Characters& out) {
    if (cascade >= std::size(out.sun_rows) || b.part < 0) return false;
    const uint8_t bit = static_cast<uint8_t>(1u << cascade);
    auto& head = heads[short_id(b.renderer) % heads.size()];
    for (uint32_t at = head; at; at = shapes[at - 1].next) {
        const auto& shape = shapes[at - 1];
        if (shape.renderer != b.renderer || shape.part != b.part || shape.model != b.model) continue;
        auto& m = out.meshes[shape.index];
        if (m.scenery != scenery) continue;
        if (!(m.sun_maps & bit) && !scenery) ++out.sun_rows[cascade];
        m.sun_maps |= bit;
        return true;
    }
    Reader look;                             // without its material it still has a shape
    const float left = own_caster_look(look, r.ptr(b.renderer, 16), pass).left;
    if (left < own::kDotStep) return r.ok;   // gone, and its shadow with it
    if (shapes.size() >= kMaxRows || !read_mesh(r, b, out, true)) return false;
    auto& m = out.meshes.back();
    m.dots = own::shadow_dots(left);
    m.scenery = scenery;
    m.sun_maps = bit;
    shapes.push_back({b.model, b.renderer, b.part, static_cast<uint32_t>(out.meshes.size() - 1), head});
    head = static_cast<uint32_t>(shapes.size());
    if (!scenery) ++out.sun_rows[cascade];
    ++out.sun_shapes;
    return true;
}

void own_sun_actor(Addr callback, uint32_t cascade, int32_t pass, own::Characters& out) {
    Reader r;
    const auto c = r.get<Callback>(callback, 0);
    if (!r.ok) { ++out.invalid; return; }
    if (c.table != kMain + own_addresses().kMeshTable) return unsupported(out, c.table);
    const Addr renderer = mesh_renderer(r, c.model, c.index);
    const BendingMesh b{c.model, renderer, c.index, c.part >= 0 ? c.part : c.alternate};
    if (!r.ok || !renderer || !own_sun_shape(r, b, cascade, pass, false, out)) ++out.invalid;
}

namespace {
// The same shape can stand in the lists of the sun and of several lamps. These are the ones that the sun does not have.
struct LampShape {
    Addr model, renderer;
    int32_t part;
    uint32_t index;
};
thread_local std::vector<LampShape> lamp_shapes;
thread_local KnownBoneBoxes lamp_boxes;

bool lamp_shape(Reader& r, const BendingMesh& b, uint8_t bit, own::Characters& out) {
    if (b.part < 0) return false;
    const auto known = [&](const auto& s) { return s.renderer == b.renderer && s.part == b.part && s.model == b.model; };
    if (out.sun_shapes) {                 // else the sun's links are from another view
        for (uint32_t at = heads[short_id(b.renderer) % heads.size()]; at; at = shapes[at - 1].next) {
            auto& m = out.meshes[shapes[at - 1].index];
            if (!known(shapes[at - 1]) || m.scenery) continue;
            if (!m.lamp_maps) m.bone_boxes.list = lamp_boxes.of(m);
            m.lamp_maps |= bit;
            return true;
        }
    }
    if (const auto it = std::ranges::find_if(lamp_shapes, known); it != lamp_shapes.end()) {
        out.meshes[it->index].lamp_maps |= bit;
        return true;
    }
    if (lamp_shapes.size() >= 1024 || !read_mesh(r, b, out, true)) return false;
    auto& m = out.meshes.back();
    m.lamp_maps = bit;
    m.bone_boxes.list = lamp_boxes.of(m);
    lamp_shapes.push_back({b.model, b.renderer, b.part, static_cast<uint32_t>(out.meshes.size() - 1)});
    ++out.lamp_shapes;
    return true;
}
}  // namespace

void own_lamp_shadows(Addr task, Addr camera, own::Characters& out) {
    lamp_shapes.clear();
    lamp_boxes.next_frame();
    LampLists lists;
    static std::atomic<uint32_t> misses{0};
    const auto missing = [&](const char* what) {
        if (const auto n = ++misses; n <= 3 || n % 1000 == 0) NXLOG_W("own", "%s could not be read (%u times): no shadow", what, n);
    };
    if (!read_lamp_lists(task, camera, lists)) return missing("the lamps that throw shadows");
    if (lists.odd) missing("one of the lamps that throw shadows");
    out.lamp_filter = {lists.soft, lists.quality ? 16u : 8u, lists.radius};
    // A material that is first met here must still count as one of the people's own.
    if (lists.count) out.first_sun_color = std::min(out.first_sun_color, static_cast<uint32_t>(out.colors.size()));
    for (uint32_t i = 0; i < lists.count; ++i) {
        const auto& entry = lists.lamps[i];
        const auto bit = static_cast<uint8_t>(1u << out.lamps.size());
        const size_t meshes = out.meshes.size(), added = lamp_shapes.size();
        bool any = false;
        const bool whole = each_row(entry.list, [&](Addr at) {
            constexpr uint8_t kLeftOut = 8;
            Reader r;
            const auto layer = r.get<uint32_t>(at, 60);
            const auto flags = r.get<uint8_t>(at, 64);
            const Addr callback = r.ptr(at, 32);
            if (r.ok && (layer != entry.layer || (flags & kLeftOut))) return;
            const auto c = r.get<Callback>(callback, 0);
            if (!r.ok) { ++out.invalid; return; }
            if (c.table != kMain + own_addresses().kMeshTable) return unsupported(out, c.table);
            const Addr renderer = mesh_renderer(r, c.model, c.index);
            if (!r.ok || !renderer) { ++out.invalid; return; }
            if (!bends(r, renderer)) return;                              // a plate with holes in it. The game has six of them, and no event that sets one up
            if (lamp_shape(r, {c.model, renderer, c.index, c.part >= 0 ? c.part : c.alternate}, bit, out)) any = true;
            else ++out.invalid;
        });
        if (whole) {
            if (any) out.lamps.push_back(entry.lamp);
            continue;
        }
        missing("who stands near a lamp");
        out.meshes.resize(meshes);
        out.lamp_shapes -= static_cast<uint32_t>(lamp_shapes.size() - added);
        lamp_shapes.resize(added);
        for (auto& m : out.meshes) m.lamp_maps &= static_cast<uint8_t>(~bit);
    }
}

// How much is left of a bending thing's old level of detail. Below 0: it changes at once, when nothing is left. Its material says so, once it has a number
// in this frame.
static float bending_left(Reader& r, const BendingMesh& mesh, int32_t next, own::Characters& out) {
    if (mesh.part == next) return -1;
    const Addr material = r.ptr(mesh.renderer, 16);
    const uint32_t index = own_material(material, out.materials, &out.colors);
    return index < out.colors.size() && out.colors[index].kind == own::CharacterColors::Kind::Plain ? own_material_left(material) : -1;
}

bool own_bending_shadow(Reader& r, const BendingMesh& mesh, int32_t next, uint32_t cascade, int32_t pass, own::Characters& out) {
    const float left = bending_left(r, mesh, next, out);
    BendingMesh one = mesh;
    if (left >= 0) one.part = shadow_level(mesh.part, next, left);
    else if (one.part == kNoPart) one.part = next;
    return one.part == kNoPart ? r.ok : own_sun_shape(r, one, cascade, pass, true, out);
}

bool own_bending_mesh(Reader& r, const BendingMesh& mesh, int32_t next, own::Characters& out) {
    const size_t before = out.meshes.size();
    for (const Level& level : own_levels(mesh.part, next, bending_left(r, mesh, next, out))) {
        if (level.part == kNoPart) continue;
        BendingMesh one = mesh;
        one.part = level.part;
        if (!read_mesh(r, one, out)) {
            out.meshes.erase(out.meshes.begin() + static_cast<ptrdiff_t>(before), out.meshes.end());
            return false;
        }
        out.meshes.back().scenery = true;
        out.meshes.back().dots = level.dots;
    }
    return true;
}

void own_characters_begin(bool anew) { boxes.begin(anew); }

void own_character_list(Addr task, Addr inputs, own::Characters& out, bool self_shadows) {
    if (!read_characters(task, inputs, out, self_shadows)) ++out.invalid;
    count_missing(out);
    previous = {out.bones.size(), out.meshes.size(), out.materials.size(), out.palettes.size()};
}

}  // namespace nxrt::games::ObeliskChamber::own_read
