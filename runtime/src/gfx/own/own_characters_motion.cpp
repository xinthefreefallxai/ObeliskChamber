// SPDX-License-Identifier: GPL-3.0-or-later
// What moved among the characters (own_characters_motion.h). See-through parts count only where they write depth: what is drawn later goes by what
// is behind the others, as in the game. Outlines count, those around see-through parts too: close by they are wider than the one pixel around a part
// that an upscaler gives the part's motion, and a see-through part without depth has none to give.
#include "own_characters_motion.h"

#include <algorithm>
#include <cstring>

namespace nxrt::own {
namespace {
bool counts(const CharacterMesh& m) { return m.id && (m.outline || !m.blended || m.depth_first); }
#include "shaders/spv/motion_characters.vert.inc"
}  // namespace

bool CharactersMotion::init(const Shared& shared) {
    constexpr VkFormat kNone = VK_FORMAT_R32G32B32A32_SFLOAT, absent[] = {kNone, VK_FORMAT_R32G32B32A32_UINT, kNone, kNone, kNone};
    return movers_.init(shared, kMotionCharactersVert, sizeof kMotionCharactersVert, absent, 3);
}

void CharactersMotion::prepare(const Context& c, std::span<const CharacterMesh* const> meshes) {
    before_.clear();
    poses_.clear();
    items_.clear();
    if (!c.motion) return;
    const bool goes_on = c.before && filled_ + 1 == c.number;
    const Characters* before = goes_on ? c.before->characters.get() : nullptr;
    const ByKey<Palette>& last = palettes_[current_];
    current_ ^= 1;
    filled_ = c.number;
    ByKey<Palette>& palettes = palettes_[current_];
    palettes.clear(meshes.size());
    const Bone* bones = c.scene->characters ? c.scene->characters->bones.data() : nullptr;    // no meshes without them
    for (const CharacterMesh* m : meshes) {
        if (!counts(*m)) continue;
        bool fresh = false;
        Palette* p = palettes.add(m->id, &fresh);
        if (!p) continue;
        if (fresh) *p = {m->pose.first, m->pose.count};
        else p->shared = p->shared || p->count != m->pose.count || (p->first != m->pose.first &&      // a stiff part and its outline have the same matrix twice
                                                                    std::memcmp(bones + p->first, bones + m->pose.first, p->count * sizeof(Bone)));
    }
    static constexpr Attribute kUnread = {};
    constexpr auto deref = [](const Attribute* a) -> const Attribute& { return *a; };
    const float back = c.scene->characters ? c.scene->characters->outlines_back() : 0.0f;
    const bool eye_moved = c.eye_before && !std::equal(c.eye_before, c.eye_before + 3, c.uniforms->eye);
    for (const CharacterMesh* m : meshes) {
        if (!counts(*m)) continue;
        const auto& colors = c.scene->characters->colors;
        const float outline = !m->outline ? 0.0f : m->material_index < colors.size() ? colors[m->material_index].outline_width : 1.0f;
        if (m->outline && !(outline > 0)) continue;   // far away their width is 0: they lie on the part
        Palette* p = palettes.add(m->id);
        if (!p || p->shared) continue;
        if (!p->looked) {
            p->looked = true;
            const Palette* was = before ? last.find(m->id) : nullptr;
            p->fresh = goes_on && (!was || (!was->shared && was->count != p->count));
            if (was && !was->shared && was->count == p->count && p->count) {
                const Bone *old = before->bones.data() + was->first, *now = c.scene->characters->bones.data() + p->first;
                if (std::memcmp(old, now, p->count * sizeof(Bone))) {
                    p->before = static_cast<uint32_t>(before_.size());
                    before_.insert(before_.end(), old, old + p->count);
                }
            }
        }
        // One that stands still has the camera's motion, which goes by the depth. A line that is set back lies in the depth where nothing is seen of it.
        // The five centimetres of a view from above are too little to matter.
        const bool still = p->before == kStill && !p->fresh, edge = m->outline && m->skin.edge.address;
        if (still && !(edge && eye_moved)) continue;
        poses_.push_back({m->pose.first, m->pose.count, m->pose.influences, still ? kAsNow : p->before, outline, edge ? 1u : 0u, back});
        const Movers::Item item = {&m->skin.geometry, {&m->skin.geometry.position, &m->skin.joints, &m->skin.weights, m->outline ? &m->skin.geometry.normal : &kUnread, m->outline ? &m->skin.edge : &kUnread}};
        // Equal ones follow each other, as in the picture: many soldiers are a few draws.
        const auto same = [&](const Movers::Item& i) { return *i.geometry == *item.geometry && std::ranges::equal(i.streams, item.streams, {}, deref, deref); };
        if (!items_.empty() && same(items_.back())) ++items_.back().count;
        else items_.push_back(item);
    }
}

void CharactersMotion::draw(Context& c, VkDescriptorSet motion, const gfx::Buffer& bones) {
    if (items_.empty()) return;
    if (c.water_motion) {
        c.stats.movers += movers_.draw(c, motion, items_);
        return;
    }
    const VkDeviceSize poses = poses_.size() * sizeof(GpuPose), old = std::max<size_t>(before_.size(), 1) * sizeof(Bone);   // no part of a buffer is empty
    constexpr VkDeviceSize kAlign = 256;                          // no device asks for more
    const VkDeviceSize at = (poses + kAlign - 1) / kAlign * kAlign;
    auto* to = static_cast<uint8_t*>(movers_.memory(c, at + old));
    if (!to) { items_.clear(); return; }
    std::memcpy(to, poses_.data(), poses);
    if (!before_.empty()) std::memcpy(to + at, before_.data(), before_.size() * sizeof(Bone));
    movers_.buffer(c, 0, 0, poses);
    movers_.buffer(c, 1, 0, c.scene->characters->bones.size() * sizeof(Bone), &bones);
    movers_.buffer(c, 2, at, old);
    c.stats.movers += movers_.draw(c, motion, items_);
}

}  // namespace nxrt::own
