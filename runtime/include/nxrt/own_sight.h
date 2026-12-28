// SPDX-License-Identifier: GPL-3.0-or-later
// Ground hidden from the player in a scouting battle. One copy of the field for this view alone.
#pragma once
#include <array>
#include <chrono>
#include <mutex>
#include <atomic>
#include <cstdint>
#include <memory>

namespace nxrt::own {
// The render thread can discover a missing image after a graph has been recorded.
// Keep the decision for this battle only, including other frames already in flight.
struct SightBattle {
    std::atomic<bool> refused{false};
    std::atomic<bool> reported{false};
    std::atomic<bool> placed{false};  // the game has handed a covered view to replay
    std::atomic<bool> shown{false};   // a cover has actually been drawn
    std::atomic<unsigned> probes{0};
    std::atomic<bool> warned{false};
    using Clock = std::chrono::steady_clock;
    // A texture upload can lag the first Place mark. Only the game thread commits at
    // that mark. Replay may keep the game's picture until its own first successful draw.
    enum class Side { Game, Replay };
    std::atomic<unsigned> consecutive_lost{0};
    bool retry_loading(uint32_t frame, Clock::time_point now = Clock::now(), Side side = Side::Game) {
        const std::lock_guard lock(mutex_);
        if (refused.load() || (side == Side::Game ? placed.load() : shown.load())) return false;
        auto& attempt = side == Side::Game ? game_ : replay_;
        if (attempt.misses && static_cast<int32_t>(frame - attempt.last) <= 0) return attempt.waiting;
        if (!attempt.misses) attempt.first = now;
        attempt.last = frame;
        ++attempt.misses;
        // Give each side at least four distinct attempts, even across a long pause.
        attempt.waiting = attempt.misses < 4 || now - attempt.first < std::chrono::seconds(2);
        return attempt.waiting;
    }

    uint32_t misses(Side side = Side::Game) const {
        const std::lock_guard lock(mutex_);
        return side == Side::Game ? game_.misses : replay_.misses;
    }

private:
    mutable std::mutex mutex_;
    struct Attempts {
        Clock::time_point first{};
        uint32_t last = 0, misses = 0;
        bool waiting = true;
    } game_, replay_;
};

struct Sight {
    static constexpr unsigned kSide = 32;
    std::array<uint8_t, kSide * kSide> covered{};
    std::shared_ptr<SightBattle> battle;
    uint32_t frame = 0;
    uint64_t pattern = 0, owner = 0, node = 0;
    float center[2]{}, cell = 0;
    float low = 0, high = 0;
    float colour[3]{}, opacity = 0, on_people = 0;
    float scale = 0, speed = 0, weight = 0;
    bool mask = false, reset = false, alternate = false, restore = false;

    bool operator==(const Sight&) const = default;

    // For diagnostics only. The game's list, including people crossing a boundary, is already the list to draw.
    bool hidden(float x, float z) const {
        const float u = (x - center[0]) / cell + kSide / 2, v = (z - center[1]) / cell + kSide / 2;
        return u >= 0 && u < kSide && v >= 0 && v < kSide &&
               covered[static_cast<unsigned>(v) * kSide + static_cast<unsigned>(u)] != 0;
    }
};
}  // namespace nxrt::own
