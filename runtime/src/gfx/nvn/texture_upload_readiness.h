// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <unordered_set>

namespace nxrt::nvn::be { struct Texture; }

namespace nxrt::nvn::be::gpu {
// Depth uploads are not implemented by tex_ensure_current. Layout dependencies
// remain necessary even when the CPU-dirty bit cannot result in an upload.
constexpr bool pool_preparation_required(bool cpu_dirty, bool depth_image, bool sampled_layout_matches) {
    return !sampled_layout_matches || (cpu_dirty && !depth_image);
}

// One clock for the game's draws and the textures requested by our scene. Only work that can wait spends time on it.
struct UploadBudget {
    int64_t pool_ms, burst_ms, backlog_n, firsts_n, loadin_frames;
    bool swap_budget, bound_defer, burst_uncompressed;
    uint64_t present = ~0ull;
    std::chrono::steady_clock::duration spent{}, cap{};
    bool burst = false;
    std::unordered_set<Texture*> firsts_frame{};  // used only for identity, cleared at the next present
    size_t own_waiting = 0;
    bool slowly = false;                         // no burst in this present (tex_refill_slowly)

    void start(uint64_t now, size_t held, bool no_burst = false) {
        present = now;
        spent = {};
        firsts_frame.clear();
        slowly = no_burst;
        burst = !slowly && static_cast<int64_t>(held + own_waiting) > backlog_n;
        own_waiting = 0;
        cap = std::chrono::milliseconds(std::max<int64_t>(0, burst ? std::max(pool_ms, burst_ms) : pool_ms));
    }

    size_t first_limit(bool unpaced, uint64_t paced_at) const {
        const bool loadin = loadin_frames > 0 && (unpaced || (paced_at && present >= paced_at && present - paced_at < static_cast<uint64_t>(loadin_frames)));
        return static_cast<size_t>(std::max<int64_t>(0, loadin ? std::min(firsts_n, backlog_n) : firsts_n));
    }
    size_t first_limit() const;

    // Count even after the ordinary budget ran out. The request that starts a burst can use its extra time.
    void first(Texture* t, size_t limit) {
        firsts_frame.insert(t);
        if (!slowly && firsts_frame.size() > limit) {
            burst = true;
            cap = std::chrono::milliseconds(std::max(pool_ms, burst_ms));
        }
    }

    bool covers(Texture* t, bool pool) const;
    bool scene_upload(Texture* t);
};
}
