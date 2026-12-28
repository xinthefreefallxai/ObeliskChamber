// SPDX-License-Identifier: GPL-3.0-or-later
// Whose depth and motion frame generation gets for a frame. The game's upscaler offers the game's while the scene is made. Our own renderer's
// picture may go over the game's later in the same frame, and offers its own then: depth and motion have to be of the picture that is shown.
#pragma once
#include <cstdint>

namespace nxrt::extras {

enum class FgSource : uint8_t { None, Game, Own };

class FgChoice {
public:
    enum class Take { No, First, Instead };
    Take offer(FgSource from) {
        if (left_out_ || from == FgSource::None || (now_ != FgSource::None && !(now_ == FgSource::Game && from == FgSource::Own))) return Take::No;
        const bool first = now_ == FgSource::None;
        now_ = from;
        return first ? Take::First : Take::Instead;
    }
    // The picture is not the one of any offer, or of both: no more offers are taken for this frame.
    void leave_out() {
        left_out_ = true;
        now_ = FgSource::None;
    }
    // What was taken is gone, another offer may come.
    void forget() { now_ = FgSource::None; }
    // What was taken could not be handed on. Another evaluation of the game's may still bring its own, but the game's never stand in for ours.
    void failed() {
        if (now_ == FgSource::Own) leave_out();
        else forget();
    }
    // The last frame with inputs had the other picture: what generation keeps of it does not fit.
    bool switched() const { return now_ != FgSource::None && last_ != FgSource::None && now_ != last_; }
    void next_frame() {
        if (now_ != FgSource::None) last_ = now_;
        now_ = FgSource::None;
        left_out_ = false;
    }
    FgSource now() const { return now_; }

    // At the present: whether a picture is generated between this one and the last. Not for the first of a row: the last one had no depth and motion
    // of its own then, or was never shown.
    bool generate(bool wanted) {
        streak_ = wanted ? streak_ + 1 : 0;
        return streak_ >= 2;
    }
    void break_off() { streak_ = 0; }
    // The picture is made but not shown. What it had is not the next one's, and the next one's motion does not start at the last shown.
    void skipped() {
        break_off();
        next_frame();
    }

private:
    FgSource now_ = FgSource::None, last_ = FgSource::None;
    bool left_out_ = false;
    int streak_ = 0;
};

// How long an image that is not used any more has to wait before it goes: until the graphics card is done with all that was recorded when it was
// retired, and for some presents, because a shown frame can still read it. Presents count, not the frame index, which more than one evaluation
// of DLSS in a frame moves on.
class FgRetired {
public:
    // At each present that was shown, or made and not shown. submitted: all that can read the image is in the graphics card's work up to there.
    // done: how far that is, never a value that only a failed submission left. True: it can go. The count of shown frames starts again
    // after a hidden one, but a window that stays hidden must not keep the image for ever.
    bool present(bool shown, uint64_t submitted, uint64_t done) {
        if (!submitted_) submitted_ = submitted;
        const bool long_ago = shown ? shown_++ > kFrames : ++hidden_ > kFrames;
        if (!shown) shown_ = 0;
        return long_ago && done >= submitted_;
    }

private:
    static constexpr uint32_t kFrames = 8;
    uint32_t shown_ = 0, hidden_ = 0;
    uint64_t submitted_ = 0;
};

}  // namespace nxrt::extras
