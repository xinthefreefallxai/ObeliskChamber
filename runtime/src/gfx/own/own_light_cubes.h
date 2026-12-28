// SPDX-License-Identifier: GPL-3.0-or-later
// [gfx] own_light_cubes: the light cubes of a place and its rooms made by our own renderer (nxrt/own_light_cubes.h says from what). The game makes two rooms
// anew in every frame; here a room is made only when something that enters it has changed: one a frame while the light only drifts, all that need it at once
// in a new place, after a cut and when the light jumps, so that nobody stands in the light of before, and four a frame while the hour takes the sun away. Where nothing changed nothing is done.
#pragma once
#include <array>
#include <memory>
#include <vector>

#include "own_part.h"

namespace nxrt::own {

class LightCubeMaker {
public:
    static constexpr uint32_t kRooms = 24;          // that are kept: more than the 17 that one view can ask for
    bool init(const Shared& shared);                // false: there are none of ours, and it has said why
    void shutdown();
    void discard();                                 // the command buffer was dropped
    // Before anybody asks for a cube in this frame, outside of a render pass. dome: Lighting::dome.
    void prepare(Context& c, const ColorMatrix& working, VkImageView dome);
    // The cube of the game's with this handle as we have made it, in SHADER_READ_ONLY_OPTIMAL. Null: the game's own is to be taken.
    VkImageView view(uint64_t handle) const { const gfx::Image* const i = image(handle); return i ? i->view : VK_NULL_HANDLE; }
    const gfx::Image* image(uint64_t handle) const;

    struct Counts { uint32_t skies = 0, rooms = 0, at_once = 0, uploads = 0, missing = 0; };
    Counts counts;                                  // since the start

private:
    struct SkyNumbers {
        float working[3][4] = {}, look[4] = {}, ramp[256][4] = {};
        bool operator==(const SkyNumbers&) const = default;
    };
    struct RoomNumbers {
        float working[3][4] = {}, sun_way[4] = {}, sun[4] = {}, above[4] = {}, below[4] = {}, open_high[4] = {}, open_low[4] = {}, lamps[9][4] = {};
        uint32_t hours[4] = {};
        bool operator==(const RoomNumbers&) const = default;
    };
    struct Cube {
        gfx::Image image;
        std::array<VkImageView, 5> levels{};        // each as six layers, to write
    };
    struct Room {
        uint64_t diffuse = 0, mirrored = 0;
        Cube soft, mirror;
        gfx::Buffer texels;
        std::shared_ptr<const RoomPictures> pictures;   // what texels holds
        std::shared_ptr<const Dome> dome;
        RoomNumbers numbers;
        uint64_t sky = 0, made = 0, used = 0;       // which sky it has, then the frames of both
        float hour = 0;
        bool ready = false;
    };
    struct Wanted { Room* room; const CubeRoom* from; RoomNumbers numbers; bool due, much, at_once; };   // much: more than a drift

    bool cube(uint32_t edge, uint32_t levels, const char* name, Cube& out);
    void drop_cube(Cube& cube);
    bool make_rays();
    Room* room_for(const CubeRoom& from, uint64_t frame);
    static bool sky_numbers(const LightCubes& from, const RoomNumbers& room, SkyNumbers& out);
    bool make_sky(Context& c, const LightCubes& from, const SkyNumbers& numbers);
    gfx::Buffer carrier(const void* data, VkDeviceSize bytes, uint64_t frame);
    bool upload(Context& c, Room& room, const CubeRoom& from);
    void make_room(Context& c, Room& room, const RoomNumbers& numbers, uint32_t number, VkImageView dome);
    void write_set(VkDescriptorSet set, const VkDescriptorBufferInfo* numbers, const VkDescriptorBufferInfo* list, const std::array<VkImageView, 3>& read, const std::array<VkImageView, 4>& written);
    void filter(Context& c, VkDescriptorSet set, uint32_t which, uint32_t edge, uint32_t to);

    const Shared* shared_ = nullptr;
    VkDescriptorSetLayout set_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkPipeline sky_pipe_ = VK_NULL_HANDLE, room_pipe_ = VK_NULL_HANDLE, smaller_pipe_ = VK_NULL_HANDLE, filter_pipe_ = VK_NULL_HANDLE;
    VkSampler sampler_ = VK_NULL_HANDLE;
    SlotSets sets_;
    gfx::Buffer numbers_[kSlots], rays_;
    struct Rays { uint32_t first = 0, count = 0; } ray_lists_[5];   // for the sky, the rough cube and the mirrored one's levels 1 to 3
    Cube sky_large_, sky_small_, sky_soft_, smaller_;
    gfx::Image glow_[2];
    std::shared_ptr<const SkyGlow> glow_held_[2];
    SkyNumbers sky_;
    uint64_t sky_number_ = 0;                       // counts the skies that were made. 0: none
    uint64_t sky_jumped_ = 0;                       // the last of them that was more than a drift: a room with an older one is far behind
    std::vector<std::unique_ptr<Room>> rooms_;
    std::vector<std::pair<uint64_t, const gfx::Image*>> views_;   // of this frame
    uint64_t logged_ = 0;
    Counts told_;                                   // counts at the last line of the log
    bool refused_ = false;                          // there was no memory for one
};

}  // namespace nxrt::own
