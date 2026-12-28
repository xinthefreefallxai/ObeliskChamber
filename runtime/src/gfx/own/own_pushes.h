// How people bend the grass and leaves around their feet: a map of the ground round the camera, a cell for each 10 cm, with the way and the strength of
// the push. Each picture adds the pushes of its people and lets the old ones fade, so that a push that lasts piles up: plants stay down for a moment
// and then rise again behind who runs through them.
#pragma once
#include <algorithm>
#include <array>
#include <bitset>
#include <cmath>
#include <cstdint>
#include <vector>

#include "nxrt/own_scene.h"

namespace nxrt::own {

class PushMap {
public:
    static constexpr int kEdge = 256, kTile = 16, kTiles = kEdge / kTile;
    static constexpr float kCell = 0.1f;                       // meters
    using Filled = std::bitset<kTiles * kTiles>;               // the tiles of a copy that are not zero

    bool any() const { return std::ranges::any_of(left_, [](float v) { return v > 0; }); }

    // A cell keeps its place in memory while the square moves over the ground: what leaves on one side makes room for what comes in on the other.
    void step(const PlantPushes& p) {
        const std::array<int, 2> low = {static_cast<int>(std::lround(p.corner[0] / kCell)), static_cast<int>(std::lround(p.corner[1] / kCell))};
        if (any()) {
            const bool away = std::abs(low[0] - low_[0]) >= kEdge || std::abs(low[1] - low_[1]) >= kEdge;
            const float keep = away ? 0 : 1 - std::clamp(p.fades, 0.0f, 1.0f);
            for (int t = 0; t < kTiles * kTiles; ++t) {
                if (left_[t] <= 0) continue;
                left_[t] = left_[t] * keep < 1.0f / 64 ? 0 : left_[t] * keep;
                each_cell(t, [&](Cell& c) { c = left_[t] > 0 ? Cell{c.x * keep, c.y * keep, c.height} : Cell{}; });
            }
            for (int axis = 0; axis < 2; ++axis) {
                const int from = low[axis] > low_[axis] ? low_[axis] + kEdge : low[axis], to = low[axis] > low_[axis] ? low[axis] + kEdge : low_[axis];
                for (int i = from; i < to && !away; ++i)
                    for (int k = 0; k < kEdge; ++k) cell(axis ? k : i, axis ? i : k) = {};
            }
        }
        low_ = low;
        std::bitset<kTiles * kTiles> met;
        for (uint32_t i = 0; p.adds > 0 && i < std::min<uint32_t>(p.count, static_cast<uint32_t>(p.points.size())); ++i) {
            const std::array<float, 4>& at = p.points[i];
            if (!(at[3] > 0)) continue;
            // Whole cells to each side of the one in the middle, and to that square's edge: 0.45 m for the 0.4 m of a person.
            const float reach = (std::floor(std::min(at[3], 2.0f) / kCell + 1e-3f) + 0.5f) * kCell;
            int first[2], last[2];
            for (int axis = 0; axis < 2; ++axis) {
                const float middle = std::clamp(at[axis * 2] / kCell - 0.5f, low[axis] - 100.0f, low[axis] + kEdge + 100.0f);
                first[axis] = std::max(static_cast<int>(std::ceil(middle - reach / kCell)), low[axis]);
                last[axis] = std::min(static_cast<int>(std::floor(middle + reach / kCell)), low[axis] + kEdge - 1);
            }
            for (int z = first[1]; z <= last[1]; ++z)
                for (int x = first[0]; x <= last[0]; ++x) {
                    const float away_x = (x + 0.5f) * kCell - at[0], away_z = (z + 0.5f) * kCell - at[2], away = std::hypot(away_x, away_z);
                    if (away >= reach) continue;
                    const float strength = away > 1e-4f ? (1 - away / reach) / away * p.adds : 0;
                    if (cells_.empty()) cells_.resize(kEdge * kEdge);
                    Cell& c = cell(x, z);
                    c = {c.x + away_x * strength, c.y + away_z * strength, at[1]};
                    met.set(tile_of(x, z));
                }
        }
        for (int t = 0; t < kTiles * kTiles; ++t)
            if (met[t]) left_[t] += p.adds * static_cast<float>(p.count);
    }

    // out: kEdge x kEdge cells. filled: of what `out` had before, brought up to date.
    struct Packed { int16_t way[2]; float height; };           // the way with its strength, 1 is 1024. How high the foot stands
    void write(Packed* out, Filled& filled) const {
        for (int t = 0; t < kTiles * kTiles; ++t) {
            const bool live = left_[t] > 0;
            if (!live && !filled[t]) continue;
            filled[t] = live;
            for (int z = 0; z < kTile; ++z)
                for (int x = 0; x < kTile; ++x) {
                    const size_t i = static_cast<size_t>((t / kTiles) * kTile + z) * kEdge + (t % kTiles) * kTile + x;
                    out[i] = live ? packed(cells_[i]) : Packed{};
                }
        }
    }

private:
    struct Cell { float x = 0, y = 0, height = 0; };
    static Packed packed(const Cell& c) {
        const auto part = [](float v) { return static_cast<int16_t>(std::clamp(v * 1024, -32767.0f, 32767.0f)); };
        return {{part(c.x), part(c.y)}, c.height};
    }
    static size_t tile_of(int x, int z) { return static_cast<size_t>((z & (kEdge - 1)) / kTile) * kTiles + (x & (kEdge - 1)) / kTile; }
    Cell& cell(int x, int z) { return cells_[static_cast<size_t>(z & (kEdge - 1)) * kEdge + (x & (kEdge - 1))]; }
    template <class F> void each_cell(int t, F f) {
        for (int z = 0; z < kTile; ++z)
            for (int x = 0; x < kTile; ++x) f(cell((t % kTiles) * kTile + x, (t / kTiles) * kTile + z));
    }

    std::vector<Cell> cells_;                                  // none before the first push
    std::array<float, kTiles * kTiles> left_ = {};             // no cell of the tile has a stronger push. 0: they are empty
    std::array<int, 2> low_ = {};
};

}  // namespace nxrt::own
