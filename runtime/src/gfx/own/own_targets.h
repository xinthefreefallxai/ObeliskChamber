// SPDX-License-Identifier: GPL-3.0-or-later
// Whole pictures for the steps between the scene and the last one (own_blurs.h, own_focus.h). Each step reads the picture of the one before it and
// writes a new one, so two of a size are enough for all of them, however many run in a frame.
#pragma once
#include <volk.h>

#include <cstdint>

#include "nxrt/gfx.h"
#include "own_pipelines.h"

namespace nxrt::own {

struct Shared;

// There was no memory for a picture, or for one of several that are needed together. It is not tried again in each frame, which would be a stutter in each,
// but kPipelineRetry frames later or at another size.
struct NotMade {
    uint64_t at = 0;                      // the frame. 0: nothing failed
    VkExtent2D size = {};
    uint64_t frames = kPipelineRetry;     // so many are waited
    bool waits(uint64_t frame, VkExtent2D e) const { return at && size.width == e.width && size.height == e.height && frame - at < frames; }
    bool note(bool made, uint64_t frame, VkExtent2D e) {
        *this = made ? NotMade{} : NotMade{frame, e};
        return made;
    }
};

// There was no memory for a buffer that a scene needs. It is small, so each frame tries again. The log says so once until there is one.
class Shortage {
public:
    bool note(bool made, const char* name, uint64_t bytes);   // gives made

private:
    bool told_ = false;
};

class Targets {
public:
    static constexpr uint64_t kFreeAfter = 120;   // finished frames without a use: a guess, two seconds at 60 a second. An effect that comes back sooner finds
                                                  // its memory, and a cutscene that is over gives it to what comes next
    static constexpr uint64_t kAgainAfter = kPipelineRetry;   // frames until one that could not be made is tried again
    // A picture of kSceneFormat to draw on, other than `read` and `also`, which are still needed. Nothing of what it held is kept. Good until the second take of this size
    // after it. Null: there is no memory for it.
    const gfx::Image* take(const Shared& shared, uint64_t frame, VkExtent2D size, VkImageView read, VkImageView also = VK_NULL_HANDLE);
    // Once for each finished frame: gives back what was not used for a while.
    void end(const Shared& shared, uint64_t frame);
    void shutdown(gfx::Device& dev);

private:
    struct Target {
        gfx::Image image;
        uint64_t used = 0;                // the frame
    };
    Target targets_[5];                   // two of the size the scene is drawn at, two of the finished one's, one of the late effects'
    NotMade none_;
};

}  // namespace nxrt::own
