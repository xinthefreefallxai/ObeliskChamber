// SPDX-License-Identifier: GPL-3.0-or-later
// Gives DLSS's memory back after a change of its mode, size or model while FSR 3 makes the frames in between (temporal_dlss.cpp).
//
// Streamline makes a new DLSS instance at such a change and lets the old one go three presents later. It counts only the presents that go
// through it. FSR 3 frame generation presents through AMD's swapchain, so there every change left an instance behind until the game ended
// (at 4K about 925 MB for a render scale changed and changed back). So the new instance gets a viewport of its own there, and the old
// viewport is freed as soon as the graphics card has finished the frames that used it.
#pragma once
#include <cstdint>
#include <functional>

namespace nxrt::extras {

class DlssInstances {
public:
    static constexpr uint32_t kPlaces = 4;   // one in use, the others wait for the card: more than there are frames in flight

    explicit DlssInstances(int user) : user_(static_cast<uint32_t>(user)) {}

    // The viewport in use. `first`: the one a user has as long as nothing is moved.
    uint32_t viewport(uint32_t first) const { return place_ ? 2u + user_ * (kPlaces - 1) + place_ : first; }
    void made() { made_ = true; }     // an evaluation was recorded: the viewport holds an instance
    void freed() { made_ = false; }   // the caller freed the viewport itself

    // Before new options are set. The next viewport to use; `free` gets the old one, through `later`, which runs what it is given once the card
    // has finished everything recorded so far. Nothing moves while there is no instance yet, or while every other place still waits for the card.
    bool move(uint32_t first, const std::function<void(std::function<void()>)>& later, std::function<void(uint32_t)> free) {
        if (!made_) return false;
        for (uint32_t next = 0; next < kPlaces; ++next) {
            if (next == place_ || waiting_[next]) continue;
            const uint32_t old = place_, old_viewport = viewport(first);
            place_ = next;
            made_ = false;
            waiting_[old] = true;
            later([this, old, old_viewport, free = std::move(free)] {
                free(old_viewport);
                waiting_[old] = false;
            });
            return true;
        }
        return false;
    }

private:
    const uint32_t user_;
    uint32_t place_ = 0;
    bool made_ = false;
    bool waiting_[kPlaces] = {};
};

}  // namespace nxrt::extras
