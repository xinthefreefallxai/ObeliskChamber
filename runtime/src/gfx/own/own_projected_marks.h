// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "own_mark_buffer.h"
#include "own_part.h"

namespace nxrt::own {
struct Particles;
// Only the upload belongs to a slot. Everything that came from the particles may go
// as soon as the tile lists are made. Motion belongs to the emitter's owner.
class ProjectedMarks {
public:
    void prepare(const Shared& shared, Context& c);
    void shutdown(gfx::Device& dev);
private:
    MarkBuffer boxes_;
    std::vector<uint32_t> upload_;
    gfx::Buffer slots_[kSlots];
    uint64_t used_[kSlots] = {};
    uint32_t warned_ = 0;
    void collect(const Shared& shared, Context& c, const Particles& particles, const MarkBins& layout);
};
} // namespace nxrt::own
