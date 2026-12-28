// SPDX-License-Identifier: GPL-3.0-or-later
// For the tests: one view as the game lays it out in memory, with its camera and the mark that says "another camera". Its scene cannot be read, so of a reading only
// the marks come out, as after one that failed.
#pragma once
#include <array>
#include <cmath>
#include <memory>
#include <utility>
#include "ObeliskChamber_own_graph.h"
#include "ObeliskChamber_own_reader.h"
#include "ObeliskChamber_own_ticket.h"
#include "nxrt/own_takeover.h"

namespace nxrt::games::ObeliskChamber::own_read {

class MarkedView {
public:
    static constexpr Addr kRefused = 0x5550000;            // no memory of the game's
    float eye[3] = {0, 1.5f, 4}, turn = 0, roll = 0, zoom = 2;
    bool said = false, camera_there = true;

    MarkedView() : usual_(std::exchange(snapshot_span, [](Addr at, uint64_t) { return at < kRefused || at >= kRefused + 0x1000; })) {
        stack_[kArgumentSlot / 8] = at(argument_);
        argument_[16 / 8] = id() + 0x528;
        view_[0x18 / 8] = at(frame_);
        view_[0x288 / 8] = at(ring_);                      // the owner of the camera's block, which lies 40 bytes into it
        owner_[40 / 8] = at(ring_) + 40;
        inputs_[0] = at(owner_);
        c_.x[31] = at(stack_);
        c_.x[21] = at(inputs_);
        c_.x[20] = kRefused;
    }
    ~MarkedView() { snapshot_span = usual_; }
    MarkedView(const MarkedView&) = delete;
    MarkedView& operator=(const MarkedView&) = delete;

    Addr id() const { return at(view_); }
    // As the graph's start sees it.
    ViewStart start() {
        write();
        return own_view_start(at(argument_), at(inputs_));
    }
    // As the depth pass reads it. What comes out has `lost` with the marks.
    std::shared_ptr<const own::FrameScene> read(uint32_t frame, bool cut_short = false) {
        write();
        auto got = std::make_shared<own::FrameScene>();
        own::FrameScene* before = own::scene_of_graph(got.get());
        Given given;
        given.frame = frame;
        given.cut_short = cut_short;
        own_read_frame(c_, given);
        own::scene_of_graph(before);
        return got;
    }

private:
    template<class T> static Addr at(const T& words) { return reinterpret_cast<Addr>(words.data()); }
    void write() {
        const float s = std::sin(turn), c = std::cos(turn), rs = std::sin(roll), rc = std::cos(roll);
        const float right[3] = {c, 0, -s}, up[3] = {0, 1, 0}, back[3] = {s, 0, c};
        for (int i = 0; i < 3; ++i) {
            block_[i] = rc * right[i] + rs * up[i];
            block_[4 + i] = rc * up[i] - rs * right[i];
            block_[8 + i] = back[i];
        }
        for (int row = 0; row < 12; row += 4) block_[row + 3] = -(block_[row] * eye[0] + block_[row + 1] * eye[1] + block_[row + 2] * eye[2]);
        block_[12] = zoom * 9 / 16;                        // the projection's first two rows
        block_[17] = zoom;
        ring_[(40 + 24) / 8] = camera_there ? at(block_) : kRefused;
        ring_[(40 + 24) / 8 + 1] = 0x1d0;
        frame_[0x140 / 8] = said;
    }
    bool (*usual_)(Addr, uint64_t);
    alignas(16) std::array<Addr, 1024> stack_ = {};
    alignas(16) std::array<Addr, 0x600 / 8> argument_ = {}, frame_ = {}, ring_ = {}, inputs_ = {}, owner_ = {}, view_ = {};
    alignas(16) std::array<float, 0x1d0 / 4> block_ = {};
    ::Ctx c_ = {};
};

}  // namespace nxrt::games::ObeliskChamber::own_read
