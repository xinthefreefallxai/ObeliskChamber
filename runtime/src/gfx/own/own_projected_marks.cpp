// SPDX-License-Identifier: GPL-3.0-or-later
#include "own_projected_marks.h"
#include "own_sky.h"
#include "own_textures.h"
#include "mark_pose.h"
#include "nxrt/own_effects.h"
#include "nxrt/log.h"

namespace nxrt::own {
void ProjectedMarks::collect(const Shared& shared, Context& c, const Particles& particles, const MarkBins& layout) {
    const auto& frame = *c.uniforms;
    const float light = light_scale(c.scene->light);
    // As the game lists them, the last on top. Only what flies is sorted by priority and distance.
    for (const auto& e : particles.marks) {
        if (e.kind >= particles.kinds.size() || !particles.kinds[e.kind] || e.first > particles.particles.size() ||
            e.count > particles.particles.size() - e.first || !e.count || !(e.fade > 0)) continue;
        const auto& kind = *particles.kinds[e.kind];
        std::array<uint32_t, 3> images = {};
        for (int i = 0; i < 3; ++i)
            if (kind.map[i]) images[i] = shared.textures->texture(c, kind.map[i]);
        GroundMark row{};
        if (!mark_inputs(row, kind, images, light)) continue;
        const Way way(kind.drag);
        const auto first = boxes_.visible.size();
        for (uint32_t i = 0; i < e.count; ++i) {
            const auto& p = particles.particles[e.first + i];
            const auto& axes = p.axes < particles.axes.size() ? particles.axes[p.axes] : e.axes;
            const bool tinted = e.first_tint != kNoTints && size_t{e.first_tint} + i < particles.tints.size();
            MarkBox box;
            float ahead;
            if (!projected::pose(kind, e, p, axes, way, frame.clip + 12, row, box, ahead, tinted ? particles.tints[e.first_tint + i] : ParticleTint{1, 1, 1, 1})) continue;
            const auto range = layout.bounds(frame.clip, frame.screen, frame.jitter[3], c.area.extent.width, box.centre, box.axes);
            if (!range.empty()) boxes_.surround(box);
            boxes_.add_particle(row, range, kind, p.born, ahead, i);
        }
        boxes_.finish_emitter(first, kind.order);
    }
    boxes_.keep_last();
}

void ProjectedMarks::shutdown(gfx::Device& dev) {
    for (auto& slot : slots_) {
        if (slot) dev.destroy_buffer(slot);
        slot = {};
    }
    boxes_ = {};
    upload_ = {};
}

void ProjectedMarks::prepare(const Shared& shared, Context& c) {
    auto& b = slots_[c.slot];
    if (b && c.number - used_[c.slot] > 600) {
        shared.retired->push(b, c.number);
        b = {};
    }
    c.warm_marks = shared.textures && shared.textures->indexed();
    const auto& fx = c.scene->effects;
    if (!fx || !fx->particles || fx->particles->marks.empty() || !c.warm_marks) return;
    const auto area = c.area.extent;
    if (!area.width || !area.height) return;
    MarkBins layout(area.width, area.height, MarkBins::kLimit);
    boxes_.clear();
    collect(shared, c, *fx->particles, layout);
    if (boxes_.excess && (++warned_ == 1 || warned_ % 300 == 0))
        NXLOG_W("own", "more than %u visible effect marks, %llu over the limit in this view (%u such views)",
                MarkBins::kLimit, static_cast<unsigned long long>(boxes_.excess), warned_);
    if (boxes_.visible.empty()) return;
    layout = MarkBins(area.width, area.height, static_cast<uint32_t>(boxes_.visible.size()));
    const auto bytes = boxes_.bytes(layout);
    if (!b || b.size < bytes) {
        gfx::Buffer next;
        shared.retired->room();
        if (shared.dev->create_buffer(std::bit_ceil(bytes), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, gfx::MemoryUse::Upload, &next, "own marks on surfaces") != VK_SUCCESS) {
            NXLOG_W("own", "could not upload %u effect marks", layout.count);
            return;
        }
        shared.retired->push(b, c.number);
        b = next;
    }
    // The tile lists need read-modify-write. Read back from cached memory only,
    // then stream the finished buffer to the write-combined upload in one copy.
    upload_.resize(static_cast<size_t>(bytes / sizeof(uint32_t)));
    if (!b.mapped || !boxes_.write(layout, upload_)) {
        NXLOG_W("own", "could not fill the buffer for %u effect marks", layout.count);
        return;
    }
    std::memcpy(b.mapped, upload_.data(), static_cast<size_t>(bytes));
    shared.dev->flush_buffer(b);
    used_[c.slot] = c.number;
    c.mark_buffer = &b;
    c.mark_boxes = &boxes_;
    c.stats.projected_marks = layout.count;
}
} // namespace nxrt::own
