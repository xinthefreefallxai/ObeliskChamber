// SPDX-License-Identifier: GPL-3.0-or-later
// The motion of the world's things that move by themselves, that the wind or a person moves, or that turn to the camera (own_motion.h). WorldPart hands over its usable draws.
#pragma once
#include <vector>

#include "own_motion.h"
#include "own_world_shadow.h"

namespace nxrt::own {

// The maps of the pushes against plants (Pushes in shaders/sway.glsl): this frame's and the last one's. Null: there were none.
struct PushMaps {
    const gfx::Buffer *now = nullptr, *before = nullptr;
};

class WorldMotion {
public:
    bool init(const Shared& shared);
    void shutdown();
    void try_again() { movers_.try_again(); }
    void ahead() { movers_.ahead(), swaying_.ahead(); }
    // For every scene that was drawn whole, also without items (Part::look_for_motion). sorted: the instances that the graphics card gets, by Item::base. In those of swaying things `mover`
    // becomes `before` of shaders/motion_sway.vert. first_material: of the scene's materials in the frame's list.
    void prepare(const Context& c, std::span<const WorldShadows::Item> items, Instance* sorted, const gfx::Buffer& instances,
                 uint32_t first_material, const PushMaps& pushes);
    void draw(Context& c, VkDescriptorSet motion);

private:
    struct Moved {
        uint64_t key;
        const Geometry* geometry;
        const float *now, *before;        // before: null when it was not there
        uint32_t place;                   // in the sorted instances, for a swaying thing
        uint32_t dots;                    // own::dots, of what does not sway
    };
    const Textures* textures_ = nullptr;
    Movers movers_, swaying_;             // swaying: also those that move besides
    ByKey<uint32_t> places_[2];           // instance by object and mover, for this frame and the last one
    ByKey<bool> stood_;                   // where objects stood in the last frame, by object and place. Filled when something is not found
    uint32_t current_ = 0;
    uint64_t filled_ = 0;                 // the frame of places_[current_]
    std::vector<Moved> moved_, bent_;     // bent: of the swaying things
    std::vector<Movers::Item> items_, sway_items_;
    const gfx::Buffer* instances_ = nullptr;
    PushMaps pushes_;
    gfx::Buffer none_;                    // a map without pushes
    const Shared* shared_ = nullptr;
    uint32_t first_material_ = 0;
};

}  // namespace nxrt::own
