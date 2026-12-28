// SPDX-License-Identifier: GPL-3.0-or-later
// The game's two histories of the visible area and its enlargement before projection.
#pragma once
#include <algorithm>
#include <cmath>
#include "nxrt/own_sight.h"

namespace nxrt::own {
class SightHistory {
    static constexpr unsigned n = Sight::kSide;
    using Field = std::array<float, n * n>;
    Field current_{}, alternate_{};
    std::weak_ptr<SightBattle> battle_;
    uint64_t owner_ = 0, last_ = 0;
    float x_ = 0, z_ = 0, cell_ = 0;
    bool saved_ = false;
public:
    using Expanded = std::array<float, 4 * n * n>;
    void clear() { owner_ = 0; }
    // The field lies in the world, so a camera that jumps leaves it alone. A change that is running also goes on after frames without it: its
    // share is of the time since it began.
    void update(const Sight& view, uint64_t frame, Expanded& out) {
        const bool missed = last_ + 1 != frame && !view.alternate;
        const bool first = view.reset || !owner_ || owner_ != view.owner || missed || battle_.lock() != view.battle ||
                           view.center[0] != x_ || view.center[1] != z_ || view.cell != cell_;
        if (first) saved_ = false;
        if (view.restore && saved_) current_ = alternate_;
        auto& next = view.alternate ? alternate_ : current_;
        for (size_t i = 0; i < next.size(); ++i) {
            const float now = view.covered[i] / 255.0f;
            if (first) current_[i] = now;
            next[i] = std::lerp(current_[i], now, view.weight);
        }
        if (view.alternate) saved_ = true;
        owner_ = view.owner;
        x_ = view.center[0];
        z_ = view.center[1];
        cell_ = view.cell;
        last_ = frame;
        battle_ = view.battle;
        // The copy uses nearest sampling. Only projection filters the doubled field.
        for (unsigned y = 0; y < n * 2; ++y)
            for (unsigned x = 0; x < n * 2; ++x)
                out[y * (n * 2) + x] = next[(y / 2) * n + x / 2];
    }
};
}  // namespace nxrt::own
