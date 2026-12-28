// SPDX-License-Identifier: GPL-3.0-or-later
// The see-through things of the world part (Scene::clear_draws): water and fog in a mesh, the only kinds that the game has. Water is drawn from far
// to near, fog in the list's order. Water comes after everything solid and the sky, and looks at a copy of what lies behind it (Context::behind_color). Fog in a mesh comes
// after the scene's fog by distance, in Stage::Mist: what lies behind it is hazy, not its own colour.
#pragma once
#include <map>
#include <set>
#include <vector>

#include "own_motion.h"
#include "own_water_history.h"
#include "own_part.h"

namespace nxrt::own {

class WorldClear {
public:
    // False: they are left out, the rest of the world is drawn.
    bool init(const Shared& shared);
    void shutdown();
    void try_again() {                                    // Part::try_again
        std::erase_if(pipelines_, [](const auto& p) { return !p.second; });
        still_.try_again();
        history_.try_again();
        refused_.clear();
    }
    void ahead();                                         // Part::ahead
    void prepare(Context& c, uint32_t first_material);    // of the scene's materials in the frame's list
    bool wants_behind() const { return first_fog_ > first_water_; }   // the water. A picture hides what is behind it
    float reads_behind_color() const { return reach_; }   // Part::reads_behind_color. Water that does not bend what is behind it lies over the picture
    bool reflects() const { return first_ray_ < items_.size() && wants_behind(); }
    bool prepare_water(Context& c);
    void water_shortage(const Context& c) { if (ray_) history_.shortage(*shared_, c); }
    void trace(Context& c, const gfx::Buffer& zero);
    void keep(Context& c, VkImageView color, VkImageView depth);
    bool wants_people() const { return asks_for_people_; }
    bool has_pictures() const { return first_water_ != 0; }
    bool has_mist() const { return first_fog_ < first_ray_; }
    enum class Pass { Seen, Water, Mist, Ray };                // the water that bends, which only marks where it is (Part::draw_seen), pictures and water, fog
    bool draw(Context& c, const gfx::Buffer& zero, Pass pass);   // zero: what an attribute reads that a mesh does not have. False: something was left out
    void draw_motion(Context& c, VkDescriptorSet motion); // of the pictures that were drawn: they have none
    enum class Group : uint32_t { Picture, Water, Fog, Ray, Reflected };  // of the kinds that one shader draws, in the order they are drawn

private:
    static constexpr int kAttributes = 5;                 // the locations of shaders/world.vert
    struct Key {
        uint32_t formats[kAttributes];
        Group group;
        bool strip, in_depth, seen;                             // seen: for Pass::Seen
        auto operator<=>(const Key&) const = default;
    };
    struct Item {
        const Draw* draw;
        uint32_t instance, look;                          // in Scene::instances, in Scene::clear_looks
        float far;                                        // along the view
        VkCullModeFlags cull = VK_CULL_MODE_NONE;         // these and the next are draw's, for draw_motion
        bool clockwise = false, drawn = false;
    };
    static Key key_for(const Geometry& g, Group group, bool in_depth, bool seen = false);
    VkPipeline pipeline(const Key& key);
    bool ready_for_rays(Context& c, size_t first);
    VkQueryPool visibility_ = VK_NULL_HANDLE;
    uint64_t view_ = 0, since_ = 0;
    uint64_t queried_[kSlots] = {};
    uint64_t answer_ = 0;
    bool hidden_ = false;
    bool measure_ = false;
    gfx::Buffer* memory(Context& c, gfx::Buffer (&buffers)[kSlots], Shortage& none, VkDeviceSize bytes, const char* name);

    const Shared* shared_ = nullptr;
    VkDescriptorSetLayout set_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkShaderModule vs_ = VK_NULL_HANDLE, water_ = VK_NULL_HANDLE, fog_ = VK_NULL_HANDLE, picture_ = VK_NULL_HANDLE, mark_ = VK_NULL_HANDLE;
    VkSampler smooth_ = VK_NULL_HANDLE, sharp_ = VK_NULL_HANDLE;
    bool start_rays();
    WaterHistory history_;
    VkDescriptorSetLayout ray_set_ = VK_NULL_HANDLE;
    VkPipelineLayout ray_layout_ = VK_NULL_HANDLE;
    SlotSets ray_sets_;
    uint64_t retry_ = 0;
    uint32_t unavailable_ = 0;
    VkShaderModule ray_ = VK_NULL_HANDLE, reflected_ = VK_NULL_HANDLE;
    bool traced_ = false;
    size_t first_ray_ = 0;
    SlotSets sets_;                                       // one of each Pass for each slot
    Shortage no_instances_, no_looks_;
    gfx::Buffer instances_[kSlots], looks_[kSlots], no_fog_;   // no_fog_: all 0, for an exposure too
    std::map<Key, VkPipeline> pipelines_;
    Movers still_;                                        // for draw_motion
    bool has_still_ = false;
    std::vector<Movers::Item> windows_;                   // draw_motion's, kept for their memory
    std::vector<uint32_t> window_places_;                 // and the instance of each
    std::map<Key, Refused> refused_;                             // as in the world
    std::vector<Item> items_;                             // this frame's, in the order they are drawn
    size_t first_water_ = 0, first_fog_ = 0;              // in items_
    uint32_t first_material_ = 0;
    uint32_t within_ = 0;                                 // how often the camera was in a box of fog, for the log
    float reach_ = -1;                                    // how far waves bend the view, below 0: none does
    bool asks_for_people_ = false;                        // and has a number of its own for them (ClearLook::people)
};

}  // namespace nxrt::own
