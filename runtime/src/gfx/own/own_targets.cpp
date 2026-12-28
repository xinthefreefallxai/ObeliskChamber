// SPDX-License-Identifier: GPL-3.0-or-later
// The pictures that the steps after the scene share (own_targets.h).
#include "own_targets.h"

#include <string>

#include "nxrt/log.h"
#include "own_part.h"

namespace nxrt::own {

bool Shortage::note(bool made, const char* name, uint64_t bytes) {
    if (made) told_ = false;
    else if (!std::exchange(told_, true))
        NXLOG_W("own", "%s: no memory for %llu bytes. Where ours needs it the game's picture is shown until there is", name, static_cast<unsigned long long>(bytes));
    return made;
}

const gfx::Image* Targets::take(const Shared& shared, uint64_t frame, VkExtent2D size, VkImageView read, VkImageView also) {
    const auto same = [&](VkExtent2D e) { return e.width == size.width && e.height == size.height; };
    Target* to = nullptr;
    for (Target& t : targets_) {
        if (t.image && (t.image.view == read || t.image.view == also)) continue;
        if (t.image && same({t.image.extent.width, t.image.extent.height})) {
            t.used = frame;
            return &t.image;
        }
        // Else in an empty place, or in that of another size which was not used for the longest time.
        if (!to || (to->image && (!t.image || t.used < to->used))) to = &t;
    }
    if (none_.waits(frame, size)) return nullptr;
    shared.retired->push(to->image, frame);
    *to = {};
    gfx::ImageDesc id;
    id.width = size.width;
    id.height = size.height;
    id.format = kSceneFormat;
    id.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    id.name = "own picture between two steps";
    std::string why;
    if (shared.dev->create_image(id, &to->image, &why) != VK_SUCCESS) {
        NXLOG_E("own", "a %ux%u picture between two steps: %s. What needs it is left out for a while", size.width, size.height, why.c_str());
        to->image = {};
        none_.note(false, frame, size);
        return nullptr;
    }
    none_ = {};
    to->used = frame;
    return &to->image;
}

void Targets::end(const Shared& shared, uint64_t frame) {
    for (Target& t : targets_) {
        if (!t.image || frame - t.used < kFreeAfter) continue;
        shared.retired->push(t.image, frame);
        t = {};
    }
}

void Targets::shutdown(gfx::Device& dev) {
    for (Target& t : targets_) {
        if (t.image) dev.destroy_image(t.image);
        t = {};
    }
    none_ = {};
}

}  // namespace nxrt::own
