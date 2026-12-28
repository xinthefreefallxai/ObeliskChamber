// SPDX-License-Identifier: GPL-3.0-or-later
// See own_light_cubes.h. Our cubes have 16-bit floats, which every card can write and read smoothly; the game's small ones are optional for writing.
#include "own_light_cubes.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "nxrt/config.h"
#include "nxrt/log.h"
#include "own_pipelines.h"

#include "shaders/spv/light_cube_filter.comp.inc"
#include "shaders/spv/light_cube_room.comp.inc"
#include "shaders/spv/light_cube_sky.comp.inc"
#include "shaders/spv/light_cube_smaller.comp.inc"

namespace nxrt::own {
namespace {
constexpr const char* kTag = "own";
constexpr float kPi = 3.14159265f;
constexpr VkFormat kFormat = VK_FORMAT_R16G16B16A16_SFLOAT;
constexpr VkImageLayout kNone = VK_IMAGE_LAYOUT_UNDEFINED, kWrite = VK_IMAGE_LAYOUT_GENERAL, kRead = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, kCopied = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
constexpr VkPipelineStageFlags2 kCompute = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, kReaders = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | kCompute, kCopy = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
constexpr VkAccessFlags2 kStored = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, kSampled = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
constexpr uint32_t kViewRooms = 17;                // a view's 8 boxes, the 8 of a fixed exposure's, and the whole place
constexpr uint32_t kSkySets = 2, kRoomSets = 3, kSets = kSkySets + kRoomSets * kViewRooms;
constexpr uint32_t kLarge = 128, kSmall = 8, kSkySoft = 32, kSoft = 16, kLevels = 4;
constexpr VkDeviceSize kSkyBytes = 4352, kRoomBytes = 512, kTexelBytes = VkDeviceSize{4} * RoomPictures::kPictures * RoomPictures::kTexels;
// How much a light may have changed since a room was made for it to be a drift, as with a running hour. More is a jump. Guesses: the game's clock goes on by a
// second or so in a frame, and a twentieth of the light is about what is seen side by side.
constexpr float kDriftHours = 0.05f, kDriftLight = 0.05f;
// And how much is no change at all: a thousandth of a light, an eighth of a step of the screen at most. The game's cubes themselves have steps of a hundredth.
// Without it a running clock has a room made in every frame, at noon too, when nothing can be seen to change for minutes.
constexpr float kHair = 0.001f;
// How many rooms a frame are made while the hour itself moves the light by more than a drift, as in the seconds in which the sun goes or the moon comes in.
// All of them would be a millisecond in every frame of those seconds. The game makes two in every frame, so with four nobody waits longer than there.
constexpr int kPace = 4;

struct Push { uint32_t first, count; int32_t edge, to; };

void barrier(VkCommandBuffer cb, const gfx::Image& image, VkImageLayout from, VkImageLayout to, VkPipelineStageFlags2 src, VkAccessFlags2 did, VkPipelineStageFlags2 dst, VkAccessFlags2 does) {
    VkImageMemoryBarrier2 b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    b.srcStageMask = src;
    b.srcAccessMask = did;
    b.dstStageMask = dst;
    b.dstAccessMask = does;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image.image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
    VkDependencyInfo di = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.imageMemoryBarrierCount = 1;
    di.pImageMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cb, &di);
}

float mirrored_bits(uint32_t i) {                   // of i, as a number below 1
    uint32_t out = 0;
    for (int b = 0; b < 32; ++b) out |= (i >> b & 1u) << (31 - b);
    return static_cast<float>(out * 0x1p-32);
}
bool differs(const float* a, const float* b, int n, float share) {   // by more than a share of the largest
    float most = 0, step = 0;
    for (int i = 0; i < n; ++i) {
        most = std::max({most, std::abs(a[i]), std::abs(b[i])});
        step = std::max(step, std::abs(a[i] - b[i]));
    }
    return step > most * share;
}
void keep(float* made, const float* now, int n) {   // what is made stays as it is unless it has changed
    if (differs(made, now, n, kHair)) std::copy_n(now, n, made);
}
void keep_share(float& made, float now) {           // of something else
    if (std::abs(made - now) > kHair) made = now;
}
}  // namespace

bool LightCubeMaker::cube(uint32_t edge, uint32_t levels, const char* name, Cube& out) {
    gfx::ImageDesc id;
    id.format = kFormat;
    id.width = id.height = edge;
    id.mip_levels = levels;
    id.array_layers = 6;
    id.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    id.flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    id.name = name;
    if (shared_->dev->create_image(id, &out.image) != VK_SUCCESS) return false;
    for (uint32_t i = 0; i < levels; ++i) {
        VkImageViewCreateInfo v = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        v.image = out.image.image;
        v.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
        v.format = kFormat;
        v.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, i, 1, 0, 6};
        if (!make_view(shared_->dev->device(), v, &out.levels[i])) return false;
    }
    return true;
}

void LightCubeMaker::drop_cube(Cube& cube) {
    for (VkImageView& v : cube.levels)
        if (v) vkDestroyImageView(shared_->dev->device(), v, nullptr);
    if (cube.image) shared_->dev->destroy_image(cube.image);
    cube = {};
}

// Rays that are spread as the light that a cube is to hold: evenly by the cosine for rough surfaces, close to the middle for smooth ones. Each reads the level
// whose texels are about as large as its share of the light. The largest level of ours is the game's second: none reads the first.
// Hammersley points and GGX half angles as in Brian Karis, Real Shading in Unreal Engine 4 (2013). The level from a ray's density: Mark Colbert and
// Jaroslav Křivánek, GPU-Based Importance Sampling (GPU Gems 3, chapter 20).
bool LightCubeMaker::make_rays() {
    std::vector<std::array<float, 4>> all;
    const auto level = [](uint32_t n, float dense, float edge) { return 1 - 0.5f * std::log2((static_cast<float>(n) * dense + 0.0001f) * 4 * kPi / (6 * edge * edge)); };
    for (uint32_t list = 0; list < 5; ++list) {
        const uint32_t n = list ? 256 : 64;
        ray_lists_[list].first = static_cast<uint32_t>(all.size());
        const float rough = static_cast<float>(list) - 1, k = std::pow(rough / 3, 4.0f);
        for (uint32_t i = 0; i < n; ++i) {
            const float u = mirrored_bits(i), around = 2 * kPi * static_cast<float>(i) / static_cast<float>(n);
            float side, high, reads;
            if (list < 2) {
                high = std::sqrt(1 - u);
                side = std::sqrt(u);
                reads = list ? level(n, high / kPi, RoomPictures::kEdge) : 0;   // the sky's has one level only, which all of them would read
            } else {
                const float half = (1 - u) / (1 + (k - 1) * u), d = half * (k - 1) + 1;   // the squared cosine of half the angle
                high = 2 * half - 1;
                if (high <= 0) continue;
                side = 2 * std::sqrt(half * (1 - half));
                reads = level(n, k / (4 * kPi * d * d), RoomPictures::kEdge);
            }
            all.push_back({side * std::cos(around), side * std::sin(around), high, std::clamp(reads - 1, 0.0f, 2.0f)});
        }
        ray_lists_[list].count = static_cast<uint32_t>(all.size()) - ray_lists_[list].first;
    }
    const VkDeviceSize bytes = all.size() * sizeof all[0];
    if (shared_->dev->create_buffer(bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, gfx::MemoryUse::Upload, &rays_, "own light cubes' rays") != VK_SUCCESS || !rays_.mapped) return false;
    std::memcpy(rays_.mapped, all.data(), bytes);
    shared_->dev->flush_buffer(rays_);
    return true;
}

bool LightCubeMaker::init(const Shared& shared) {
    if (!config_get_bool("gfx", "own_light_cubes", true)) return false;
    shared_ = &shared;
    gfx::Device& dev = *shared.dev;
    VkDevice d = dev.device();
    constexpr auto kUniform = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, kList = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, kCube = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kOut = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    constexpr auto kCs = VK_SHADER_STAGE_COMPUTE_BIT;
    const auto start = [&] {
        set_layout_ = make_set_layout(d, {{0, kUniform, 1, kCs, nullptr}, {1, kList, 1, kCs, nullptr}, {2, kCube, 1, kCs, nullptr}, {3, kCube, 1, kCs, nullptr}, {4, kCube, 1, kCs, nullptr},
                                          {5, kOut, 1, kCs, nullptr}, {6, kOut, 1, kCs, nullptr}, {7, kOut, 1, kCs, nullptr}, {8, kOut, 1, kCs, nullptr}});
        if (!set_layout_ || !sets_.init(d, set_layout_, {{kUniform, 1}, {kList, 1}, {kCube, 3}, {kOut, 4}}, kSets * kSlots)) return false;
        const VkPushConstantRange push = {kCs, 0, sizeof(Push)};
        layout_ = make_pipeline_layout(d, {set_layout_}, &push);
        VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        si.minFilter = si.magFilter = VK_FILTER_LINEAR;
        si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
        si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        si.maxLod = VK_LOD_CLAMP_NONE;
        sampler_ = make_sampler(d, si);
        if (!layout_ || !sampler_ || !make_rays()) return false;
        const auto pipe = [&](const uint32_t* code, size_t bytes, const char* name) {
            return create_pipeline(d, layout_, LocalModule(d, code, bytes), name);   // null without the module
        };
        sky_pipe_ = pipe(kLightCubeSkyComp, sizeof kLightCubeSkyComp, "the sky's light cubes");
        room_pipe_ = pipe(kLightCubeRoomComp, sizeof kLightCubeRoomComp, "a room's light cubes");
        smaller_pipe_ = pipe(kLightCubeSmallerComp, sizeof kLightCubeSmallerComp, "a light cube's smaller levels");
        filter_pipe_ = pipe(kLightCubeFilterComp, sizeof kLightCubeFilterComp, "the light cubes' filter");
        if (!sky_pipe_ || !room_pipe_ || !smaller_pipe_ || !filter_pipe_) return false;
        for (gfx::Buffer& b : numbers_)
            if (dev.create_buffer(kSkyBytes + kRoomBytes * kViewRooms, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, gfx::MemoryUse::Upload, &b, "own light cubes") != VK_SUCCESS || !b.mapped) return false;
        return cube(kLarge, 1, "own sky light", sky_large_) && cube(kSmall, 1, "own sky light, small", sky_small_) && cube(kSkySoft, 1, "own sky light, soft", sky_soft_) &&
               cube(RoomPictures::kEdge / 2, kLevels - 1, "own room light, smaller", smaller_);
    };
    if (start()) return true;
    NXLOG_E(kTag, "our light cubes could not start: the game's are used");
    shutdown();
    return false;
}

void LightCubeMaker::shutdown() {
    if (!shared_) return;
    gfx::Device& dev = *shared_->dev;
    VkDevice d = dev.device();
    for (auto& r : rooms_) {
        drop_cube(r->soft);
        drop_cube(r->mirror);
        if (r->texels) dev.destroy_buffer(r->texels);
    }
    rooms_.clear();
    for (Cube* i : {&sky_large_, &sky_small_, &sky_soft_, &smaller_}) drop_cube(*i);
    for (int i = 0; i < 2; ++i) {
        if (glow_[i]) dev.destroy_image(glow_[i]);
        glow_[i] = {};
    }
    for (gfx::Buffer* b : {&numbers_[0], &numbers_[1], &numbers_[2], &numbers_[3], &rays_}) {
        if (*b) dev.destroy_buffer(*b);
        *b = {};
    }
    static_assert(kSlots == 4);
    for (VkPipeline* p : {&sky_pipe_, &room_pipe_, &smaller_pipe_, &filter_pipe_}) drop(d, *p);
    drop(d, layout_);
    drop(d, sampler_);
    sets_.shutdown(d);
    drop(d, set_layout_);
    discard();
    refused_ = false;
    shared_ = nullptr;
}

void LightCubeMaker::discard() {
    sky_number_ = sky_jumped_ = 0;
    glow_held_[0] = glow_held_[1] = nullptr;
    for (auto& r : rooms_) {
        r->ready = false;
        r->pictures = nullptr;
    }
    views_.clear();
}

const gfx::Image* LightCubeMaker::image(uint64_t handle) const {
    for (const auto& [at, image] : views_)
        if (at == handle) return image;
    return nullptr;
}

// The one that was made for these cubes, or a new one, or the one that was not looked at for longest. Null: there is no memory for one, or all are of this frame.
LightCubeMaker::Room* LightCubeMaker::room_for(const CubeRoom& from, uint64_t frame) {
    Room* oldest = nullptr;
    for (auto& r : rooms_) {
        if (r->diffuse == from.diffuse && r->mirrored == from.mirrored) return r.get();
        if (r->used != frame && (!oldest || r->used < oldest->used)) oldest = r.get();
    }
    // One that was not seen for a while goes before a new one is made.
    if (rooms_.size() < kRooms && !refused_ && (!oldest || oldest->used + 600 > frame)) {
        auto r = std::make_unique<Room>();
        if (cube(kSoft, 1, "own room light", r->soft) && cube(RoomPictures::kEdge, kLevels, "own room light, mirrored", r->mirror)) {
            rooms_.push_back(std::move(r));
            oldest = rooms_.back().get();
        } else {
            drop_cube(r->soft);
            drop_cube(r->mirror);
            refused_ = true;
            NXLOG_W(kTag, "no memory for the light cubes of more than %zu rooms", rooms_.size());
        }
    }
    if (oldest) {
        oldest->diffuse = from.diffuse;
        oldest->mirrored = from.mirrored;
        oldest->ready = false;
    }
    return oldest;
}

void LightCubeMaker::write_set(VkDescriptorSet set, const VkDescriptorBufferInfo* numbers, const VkDescriptorBufferInfo* list, const std::array<VkImageView, 3>& read,
                               const std::array<VkImageView, 4>& written) {
    std::array<VkDescriptorImageInfo, 7> images;
    std::array<VkWriteDescriptorSet, 9> w;
    uint32_t n = 0;
    const auto put = [&](uint32_t binding, VkDescriptorType type, const VkDescriptorImageInfo* image, const VkDescriptorBufferInfo* buffer) {
        w[n++] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, binding, 0, 1, type, image, buffer, nullptr};
    };
    if (numbers) put(0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, numbers);
    if (list) put(1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, list);
    for (uint32_t i = 0; i < 3; ++i) {
        images[i] = {sampler_, read[i], kRead};
        if (read[i]) put(2 + i, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &images[i], nullptr);
    }
    for (uint32_t i = 0; i < 4; ++i) {
        images[3 + i] = {VK_NULL_HANDLE, written[i], kWrite};
        if (written[i]) put(5 + i, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &images[3 + i], nullptr);
    }
    vkUpdateDescriptorSets(shared_->dev->device(), n, w.data(), 0, nullptr);
}

void LightCubeMaker::filter(Context& c, VkDescriptorSet set, uint32_t which, uint32_t edge, uint32_t to) {
    const Push push = {ray_lists_[which].first, ray_lists_[which].count, static_cast<int32_t>(edge), static_cast<int32_t>(to)};
    vkCmdBindDescriptorSets(c.cb, VK_PIPELINE_BIND_POINT_COMPUTE, layout_, 0, 1, &set, 0, nullptr);
    vkCmdPushConstants(c.cb, layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof push, &push);
    vkCmdDispatch(c.cb, (edge + 7) / 8, (edge + 7) / 8, 6);
}

// What the sky's cubes are made from. False: a part of it cannot be used.
bool LightCubeMaker::sky_numbers(const LightCubes& from, const RoomNumbers& room, SkyNumbers& n) {
    std::memcpy(n.working, room.working, sizeof n.working);
    n.look[0] = from.saturation;
    for (int i = 0; i < 2; ++i) {
        if (!(from.glow_gain[i] > 0)) continue;
        if (!from.glow[i] || from.glow[i]->texels.size() != size_t{6} * SkyGlow::kSize * SkyGlow::kSize) return false;
        n.look[1 + i] = from.glow_gain[i];
    }
    for (uint32_t r = 0; r < 256; ++r) {
        const std::array<float, 3> v = from.ramp.size() == 256 ? from.ramp[r] : at(from.ramp, (static_cast<float>(r) + 0.5f) / 256);
        std::copy(v.begin(), v.end(), n.ramp[r]);
    }
    return true;
}

bool LightCubeMaker::make_sky(Context& c, const LightCubes& from, const SkyNumbers& n) {
    for (int i = 0; i < 2; ++i) {
        if (!(n.look[1 + i] > 0) || glow_held_[i] == from.glow[i]) continue;
        if (!glow_[i]) {
            gfx::ImageDesc id;
            id.format = VK_FORMAT_B10G11R11_UFLOAT_PACK32;
            id.width = id.height = SkyGlow::kSize;
            id.array_layers = 6;
            id.flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
            id.name = "own sky light, glow";
            if (shared_->dev->create_image(id, &glow_[i]) != VK_SUCCESS) return false;
        }
        const VkDeviceSize bytes = from.glow[i]->texels.size() * 4;
        const gfx::Buffer b = carrier(from.glow[i]->texels.data(), bytes, c.number);
        if (!b) return false;
        barrier(c.cb, glow_[i], kNone, kCopied, kCompute, 0, kCopy, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        VkBufferImageCopy copy = {};
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 6};
        copy.imageExtent = {SkyGlow::kSize, SkyGlow::kSize, 1};
        vkCmdCopyBufferToImage(c.cb, b.buffer, glow_[i].image, kCopied, 1, &copy);
        barrier(c.cb, glow_[i], kCopied, kRead, kCopy, VK_ACCESS_2_TRANSFER_WRITE_BIT, kCompute, kSampled);
        glow_held_[i] = from.glow[i];
    }
    sky_ = n;
    std::memcpy(numbers_[c.slot].mapped, &n, sizeof n);
    const VkDescriptorBufferInfo numbers = {numbers_[c.slot].buffer, 0, sizeof n}, rays = {rays_.buffer, 0, VK_WHOLE_SIZE};
    const VkDescriptorSet set = sets_[c.slot * kSets], soft = sets_[c.slot * kSets + 1];
    // Where there is no glow another cube is bound that is not looked at. It has to be in the layout that is said, so it is the small one of the rooms, which is.
    std::array<VkImageView, 3> glow{};
    for (int i = 0; i < 2; ++i) glow[i] = n.look[1 + i] > 0 ? glow_[i].view : smaller_.image.view;
    if (!sky_number_) barrier(c.cb, smaller_.image, kNone, kRead, kCompute, 0, kCompute, kSampled);
    write_set(set, &numbers, nullptr, glow, {sky_large_.levels[0], sky_small_.levels[0]});
    write_set(soft, nullptr, &rays, {sky_small_.image.view}, {sky_soft_.levels[0], sky_soft_.levels[0], sky_soft_.levels[0], sky_soft_.levels[0]});
    for (const Cube* i : {&sky_large_, &sky_small_, &sky_soft_}) barrier(c.cb, i->image, kNone, kWrite, kCompute, 0, kCompute, kStored);
    vkCmdBindPipeline(c.cb, VK_PIPELINE_BIND_POINT_COMPUTE, sky_pipe_);
    vkCmdBindDescriptorSets(c.cb, VK_PIPELINE_BIND_POINT_COMPUTE, layout_, 0, 1, &set, 0, nullptr);
    vkCmdDispatch(c.cb, kLarge / 8, kLarge / 8, 6);
    for (const Cube* i : {&sky_large_, &sky_small_}) barrier(c.cb, i->image, kWrite, kRead, kCompute, kStored, kCompute, kSampled);
    vkCmdBindPipeline(c.cb, VK_PIPELINE_BIND_POINT_COMPUTE, filter_pipe_);
    filter(c, soft, 0, kSkySoft, 0);
    barrier(c.cb, sky_soft_.image, kWrite, kRead, kCompute, kStored, kCompute, kSampled);
    ++sky_number_;
    ++counts.skies;
    return true;
}

// A buffer with these bytes to copy from in this frame. It goes by itself.
gfx::Buffer LightCubeMaker::carrier(const void* data, VkDeviceSize bytes, uint64_t frame) {
    gfx::Buffer b;
    shared_->retired->room();
    const bool ok = shared_->dev->create_buffer(bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, gfx::MemoryUse::Upload, &b, "own light cubes, on the way") == VK_SUCCESS && b.mapped;
    gfx::Buffer goes = b;
    shared_->retired->push(goes, frame);
    if (!ok) return {};
    std::memcpy(b.mapped, data, bytes);
    shared_->dev->flush_buffer(b);
    return b;
}

bool LightCubeMaker::upload(Context& c, Room& room, const CubeRoom& from) {
    if (!room.texels && shared_->dev->create_buffer(kTexelBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, gfx::MemoryUse::GpuOnly, &room.texels, "own room pictures") != VK_SUCCESS)
        return false;
    if (!from.pictures || room.pictures == from.pictures) return true;
    if (from.pictures->texels.size() * 4 != kTexelBytes) return false;
    const gfx::Buffer b = carrier(from.pictures->texels.data(), kTexelBytes, c.number);
    if (!b) return false;
    VkMemoryBarrier2 m = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr, kCompute, 0, kCopy, VK_ACCESS_2_TRANSFER_WRITE_BIT};
    VkDependencyInfo di = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.memoryBarrierCount = 1;
    di.pMemoryBarriers = &m;
    vkCmdPipelineBarrier2(c.cb, &di);
    const VkBufferCopy copy = {0, 0, kTexelBytes};
    vkCmdCopyBuffer(c.cb, b.buffer, room.texels.buffer, 1, &copy);
    m = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr, kCopy, VK_ACCESS_2_TRANSFER_WRITE_BIT, kCompute, VK_ACCESS_2_SHADER_STORAGE_READ_BIT};
    vkCmdPipelineBarrier2(c.cb, &di);
    room.pictures = from.pictures;
    ++counts.uploads;
    return true;
}

void LightCubeMaker::make_room(Context& c, Room& room, const RoomNumbers& numbers, uint32_t number, VkImageView dome) {
    static_assert(sizeof(RoomNumbers) <= kRoomBytes && sizeof(SkyNumbers) <= kSkyBytes);
    const VkDeviceSize offset = kSkyBytes + kRoomBytes * number;
    std::memcpy(static_cast<char*>(numbers_[c.slot].mapped) + offset, &numbers, sizeof numbers);
    const VkDescriptorBufferInfo info = {numbers_[c.slot].buffer, offset, sizeof numbers}, texels = {room.texels.buffer, 0, VK_WHOLE_SIZE}, rays = {rays_.buffer, 0, VK_WHOLE_SIZE};
    const uint32_t first = c.slot * kSets + kSkySets + kRoomSets * number;
    const VkDescriptorSet lit = sets_[first], halves = sets_[first + 1], filtered = sets_[first + 2];
    write_set(lit, &info, &texels, {sky_large_.image.view, sky_soft_.image.view, dome}, {room.mirror.levels[0]});
    write_set(halves, nullptr, nullptr, {}, {room.mirror.levels[0], smaller_.levels[0], smaller_.levels[1], smaller_.levels[2]});
    write_set(filtered, nullptr, &rays, {smaller_.image.view}, {room.soft.levels[0], room.mirror.levels[1], room.mirror.levels[2], room.mirror.levels[3]});
    // A frame in flight may still read what is there.
    for (const Cube* i : {&room.mirror, &room.soft}) barrier(c.cb, i->image, kNone, kWrite, kReaders, 0, kCompute, kStored);
    vkCmdBindPipeline(c.cb, VK_PIPELINE_BIND_POINT_COMPUTE, room_pipe_);
    vkCmdBindDescriptorSets(c.cb, VK_PIPELINE_BIND_POINT_COMPUTE, layout_, 0, 1, &lit, 0, nullptr);
    vkCmdDispatch(c.cb, RoomPictures::kEdge / 8, RoomPictures::kEdge / 8, 6);
    barrier(c.cb, room.mirror.image, kWrite, kWrite, kCompute, kStored, kCompute, VK_ACCESS_2_SHADER_STORAGE_READ_BIT | kStored);
    barrier(c.cb, smaller_.image, kNone, kWrite, kCompute, 0, kCompute, kStored);
    vkCmdBindPipeline(c.cb, VK_PIPELINE_BIND_POINT_COMPUTE, smaller_pipe_);
    vkCmdBindDescriptorSets(c.cb, VK_PIPELINE_BIND_POINT_COMPUTE, layout_, 0, 1, &halves, 0, nullptr);
    vkCmdDispatch(c.cb, RoomPictures::kEdge / 8, RoomPictures::kEdge / 8, 6);
    barrier(c.cb, smaller_.image, kWrite, kRead, kCompute, kStored, kCompute, kSampled);
    vkCmdBindPipeline(c.cb, VK_PIPELINE_BIND_POINT_COMPUTE, filter_pipe_);
    filter(c, filtered, 1, kSoft, 0);
    for (uint32_t i = 1; i < kLevels; ++i) filter(c, filtered, 1 + i, RoomPictures::kEdge >> i, i);
    for (const Cube* i : {&room.mirror, &room.soft}) barrier(c.cb, i->image, kWrite, kRead, kCompute, kStored, kReaders, kSampled);
    room.numbers = numbers;
    room.sky = sky_number_;
    room.made = c.number;
    room.ready = true;
    ++counts.rooms;
}

void LightCubeMaker::prepare(Context& c, const ColorMatrix& working, VkImageView dome) {
    views_.clear();
    const Light* const l = c.scene->light.get();
    const LightCubes* const from = l ? l->cubes.get() : nullptr;
    if (!shared_ || !from || !dome || from->ramp.size() < 2) return;
    // A light from above or below needs the place's own shares.
    bool domes = false;
    for (int i = 0; i < 3; ++i) domes = domes || l->sky_color[i] > 0 || l->ground_color[i] > 0;
    if (domes && !l->dome) return;
    RoomNumbers all;
    for (int i = 0; i < 9; ++i) all.working[i / 3][i % 3] = working[i];
    for (int i = 0; i < 3; ++i) {
        all.sun_way[i] = l->sun_direction[i];
        for (int k = 0; k < 3; ++k) all.sun[i] += working[3 * i + k] * from->sun[k];
        all.above[i] = l->sky_color[i] / kDomePi;
        all.below[i] = l->ground_color[i] / kDomePi;
    }
    all.sun_way[3] = from->hour_share;
    all.sun[3] = from->sky;
    all.above[3] = from->sky_saturation;
    for (int i = 0; i < 2; ++i) all.hours[i] = 4 * std::min(from->hours[i], 7u);
    SkyNumbers sky;
    if (!sky_numbers(*from, all, sky)) return;
    if (sky_number_) {
        SkyNumbers held = sky_;
        keep_share(held.look[0], sky.look[0]);
        for (int i = 1; i < 3; ++i) keep(&held.look[i], &sky.look[i], 1);
        for (uint32_t r = 0; r < 256; ++r) keep(held.ramp[r], sky.ramp[r], 3);
        std::memcpy(held.working, sky.working, sizeof held.working);
        if (held == sky_) sky = sky_;
    }
    // It is made anew only together with a room that shows it.
    bool other_sky = !sky_number_ || !(sky == sky_), jump = false;
    for (int i = 0; i < 2; ++i) {
        other_sky = other_sky || (sky.look[1 + i] > 0 && glow_held_[i] != from->glow[i]);
        jump = jump || (sky.look[1 + i] > 0) != (sky_.look[1 + i] > 0) || differs(&sky.look[1 + i], &sky_.look[1 + i], 1, kDriftLight);
    }
    jump = jump || differs(sky.look, sky_.look, 1, kDriftLight);
    for (uint32_t r = 16; r < 256; r += 32) jump = jump || differs(sky.ramp[r], sky_.ramp[r], 3, kDriftLight);
    std::vector<Wanted> wanted;
    for (const CubeRoom& r : from->rooms) {
        if (wanted.size() == kViewRooms) break;
        Room* const room = room_for(r, c.number);
        if (!room) {
            ++counts.missing;
            continue;
        }
        room->used = c.number;
        Wanted w = {room, &r, all, false, false, false};
        for (int i = 0; i < 3; ++i) {
            w.numbers.open_high[i] = r.open[2 * i];
            w.numbers.open_low[i] = r.open[2 * i + 1];
        }
        for (int i = 0; i < 27; ++i) w.numbers.lamps[i % 9][i / 9] = r.lamps[i];
        w.numbers.hours[2] = r.pictures != nullptr;
        const RoomNumbers& a = room->numbers;
        const RoomNumbers& b = w.numbers;
        if (room->ready) {
            RoomNumbers held = b;
            const auto light = [&](float (RoomNumbers::*of)[4]) {
                std::copy_n(a.*of, 4, held.*of);
                keep(held.*of, b.*of, 3);
            };
            light(&RoomNumbers::sun_way);
            light(&RoomNumbers::sun);
            light(&RoomNumbers::above);
            light(&RoomNumbers::below);
            keep_share(held.sun_way[3], b.sun_way[3]);
            keep(&held.sun[3], &b.sun[3], 1);
            keep_share(held.above[3], b.above[3]);
            if (held == a) w.numbers = a;
        }
        const float hours = std::abs(room->hour - from->hour);
        w.much = jump || room->sky < sky_jumped_ || differs(a.sun_way, b.sun_way, 3, kDriftLight) || differs(a.sun, b.sun, 3, kDriftLight) || differs(a.above, b.above, 3, kDriftLight) ||
                 differs(a.below, b.below, 3, kDriftLight) || differs(&a.sun[3], &b.sun[3], 1, kDriftLight) || differs(&a.above[3], &b.above[3], 1, kDriftLight);
        w.at_once = !room->ready || !c.previous_camera || (r.pictures && room->pictures != r.pictures) || a.hours[2] != b.hours[2] || std::min(hours, 24 - hours) > kDriftHours ||
                    std::memcmp(a.lamps, b.lamps, sizeof a.lamps) != 0 || (w.much && hours == 0);
        w.due = !room->ready || !(a == b) || (r.pictures && room->pictures != r.pictures) || (domes && room->dome != l->dome);
        wanted.push_back(w);
    }
    if (wanted.empty()) return;
    std::vector<Wanted*> turn;
    bool any = false;
    for (Wanted& w : wanted) {
        w.due = w.due || other_sky || w.room->sky != sky_number_;
        w.at_once = w.due && w.at_once;
        if (!w.due) w.room->hour = from->hour;         // a jump is one since the last frame, however long nothing was made
        any = any || w.at_once;
        if (w.due) turn.push_back(&w);
    }
    // The others take turns, the oldest first: one a frame, or some of those that the hour has left far behind. They do so beside those that need it at once
    // too: a room whose pictures can not be brought asks in every frame.
    std::stable_sort(turn.begin(), turn.end(), [](const Wanted* a, const Wanted* b) { return a->much != b->much ? a->much : a->room->made < b->room->made; });
    int turns = 0;
    for (Wanted* w : turn) {
        if (w->at_once) continue;
        if (turns == kPace || (turns && !w->much)) break;
        w->at_once = true;
        ++turns;
    }
    if (!turn.empty()) {
        const bool has_sky = !other_sky || make_sky(c, *from, sky);
        if (other_sky && has_sky && jump) sky_jumped_ = sky_number_;
        uint32_t number = 0;
        for (Wanted& w : wanted) {
            if (!w.at_once) continue;
            if (!has_sky || !upload(c, *w.room, *w.from)) {
                w.room->ready = false;
                ++counts.missing;
                continue;
            }
            make_room(c, *w.room, w.numbers, number++, dome);
            w.room->hour = from->hour;
            w.room->dome = l->dome;
        }
        counts.at_once += any;
        shared_->dev->flush_buffer(numbers_[c.slot]);
    }
    for (const Wanted& w : wanted) {
        if (!w.room->ready) continue;
        views_.emplace_back(w.from->diffuse, &w.room->soft.image);
        views_.emplace_back(w.from->mirrored, &w.room->mirror.image);
    }
    if (!logged_ || c.number >= logged_ + 300) {
        NXLOG_I(kTag, "light cubes: %zu rooms in this view, since the last line %u rooms and %u skies made, %u times all at once, %u pictures of rooms brought, %u could not be made", wanted.size(),
                counts.rooms - told_.rooms, counts.skies - told_.skies, counts.at_once - told_.at_once, counts.uploads - told_.uploads, counts.missing - told_.missing);
        told_ = counts;
        logged_ = c.number;
    }
}

}  // namespace nxrt::own
