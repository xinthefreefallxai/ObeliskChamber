// SPDX-License-Identifier: GPL-3.0-or-later
// Runs our own renderer without the game: maps a snapshot of the game's memory ([gfx] own_snapshot, nxrt/guest_snapshot.h), reads the scene
// from it with the same readers as in the game, draws it headless and writes the picture.
//   own_offline <snapshot> <picture.png> [width height [render_width render_height [step]]]
// Settings by environment, as in the game (NXRT_GFX_OWN_RENDERER_PARTS ...). With a render size the scene is drawn at that size and put together
// over many frames by the upscaler (NXRT_DLSS_UPSCALER). step, or OWN_OFFLINE_STEP: the camera goes so far to the right each
// frame, in the world's units. The sun's fits go with it, and of the distant ones one a frame, as in the game.
// OWN_OFFLINE_BENCHMARK gives the graphics card the same warmup as a smoothing run.
// Sun checks: OWN_OFFLINE_TWO_MAPS uses the short fallback, OWN_OFFLINE_CUT redraws on each frame,
// OWN_OFFLINE_SUN_EDGE overrides the active base size. Set NXRT_OWN_TURN for the 300-frame camera turn.
// Set OWN_OFFLINE_BOTTOM_FIRST to exercise the in-game viewport. Both modes save an upright PNG.
// To see what a piece of the world costs: OWN_OFFLINE_LEAVE_OUT names some of solid, clear (see-through things), wind, corners, contact, through
// (the sun through thin things), cut_out, whole (what fades in the camera's way), mirrored, lamp_shine (the lamps' highlights), lamp_shadow, sun, lamps, fog, bloom, shafts (sheets of light), particles and
// OWN_OFFLINE_EMITTERS="3", "3-9" or "-3-9": only these emitters of particles, or all but these.
// OWN_OFFLINE_NO_VALIDATION turns off the checks, whose time would hide it.
// OWN_OFFLINE_PUSH="x y z": somebody pushes the plants there aside. The game has emptied its own list before a snapshot is taken.
// OWN_OFFLINE_ANISOTROPY=1 to 16: how sharp slanted textures are, 2 without it. Most of the game's own samplers for the world and people ask for 2,
// the others for 1 and a few for 4; the tool has one for all. In the game the player's setting can raise it.
// The graphics side that makes Vulkan images of the game's textures only runs with the game, so the tool makes its own from the texture files
// in the game's memory, with the runtime's decoder. The first run takes long; the decoded textures are kept in bc7_cache next to the picture.
#include <Windows.h>
#undef near
#undef far
#include <volk.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "ObeliskChamber_game.h"
#include "ObeliskChamber_own_bone_boxes.h"
#include "ObeliskChamber_own_graph.h"
#include "ObeliskChamber_own_pushes.h"
#include "ObeliskChamber_own_reader.h"
#include "ObeliskChamber_own_steps.h"
#include "ObeliskChamber_own_ticket.h"
#include "ObeliskChamber_own_where.h"
#include "extras/taau.h"
#include "nvn/api_dlss.h"
#include "nvn/nvn_present_pass.h"
#include "nvn/nvn_texdata.h"
#include "nvn/nvn_texture_layout.h"
#include "nxrt/gfx.h"
#include "nxrt/config.h"
#include "nxrt/guest_snapshot.h"
#include "nxrt/memory.h"
#include "nxrt/own_scene.h"
#include "nxrt/render_status.h"
#include "own/own_renderer.h"
#include "own/own_sky.h"
#include "../../src/services/services_internal.h"

using namespace nxrt;

namespace {
gfx::Device* g_dev = nullptr;
std::map<std::pair<uint64_t, uint64_t>, gfx::Buffer> g_buffers;

own::Range resolve(uint64_t address, uint64_t bytes, bool) {
    auto [it, added] = g_buffers.try_emplace({address, bytes});
    if (added && mem::recording_readable(address, bytes) &&
        g_dev->create_buffer(bytes, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, gfx::MemoryUse::Upload,
                             &it->second, "offline data") == VK_SUCCESS &&
        it->second.mapped) {
        std::memcpy(it->second.mapped, reinterpret_cast<const void*>(address), bytes);
        g_dev->flush_buffer(it->second);
    }
    return {it->second.buffer, 0, it->second.buffer != VK_NULL_HANDLE};
}

// What some cards ask of the meshes: which vertex formats they use (not every card has all), and whether an index points beyond a stream (not every card
// guards against that).
void list_meshes(const own::FrameScene& scene) {
    std::map<uint32_t, uint32_t> formats;
    std::map<std::pair<uint64_t, uint64_t>, bool> seen;
    uint32_t meshes = 0, beyond = 0, unread = 0;
    const auto look = [&](const own::Geometry& g, std::initializer_list<const own::Attribute*> more) {
        if (!g.index_count || (g.index_size != 2 && g.index_size != 4) || !seen.try_emplace({g.index_address, g.position.address}, true).second) return;
        ++meshes;
        std::vector<const own::Attribute*> all = {&g.position, &g.normal, &g.uv, &g.uv2, &g.tangent, &g.pivot};
        all.insert(all.end(), more);
        for (const own::Attribute* a : all)
            if (a->address) ++formats[a->format];
        if (!mem::recording_readable(g.index_address, uint64_t{g.index_count} * g.index_size)) { ++unread; return; }
        int64_t most = 0, least = 0;
        for (uint32_t i = 0; i < g.index_count; ++i) {
            const uint8_t* at = reinterpret_cast<const uint8_t*>(g.index_address) + uint64_t{i} * g.index_size;
            uint32_t v = 0;
            std::memcpy(&v, at, g.index_size);
            most = std::max(most, int64_t{v} + g.base_vertex);
            least = std::min(least, int64_t{v} + g.base_vertex);
        }
        for (const own::Attribute* a : all)
            if (a->address && a->stride && (least < 0 || static_cast<uint64_t>(most) * a->stride >= a->bytes)) {
                if (++beyond <= 5)
                    std::printf("  beyond its stream: index %lld, %llu bytes in steps of %u, format %u, %u indices%s\n", static_cast<long long>(most),
                                static_cast<unsigned long long>(a->bytes), a->stride, a->format, g.index_count, g.strip ? " in a strip" : "");
                break;
            }
    };
    if (scene.world)
        for (const auto* list : {&scene.world->draws, &scene.world->clear_draws, &scene.world->shadow_draws})
            for (const own::Draw& d : *list) look(d.geometry, {});
    if (scene.characters)
        for (const own::CharacterMesh& m : scene.characters->meshes) look(m.skin.geometry, {&m.skin.joints, &m.skin.weights, &m.skin.edge});
    std::printf("meshes: %u, with an index beyond a stream %u, not read %u; vertex formats:", meshes, beyond, unread);
    for (const auto& [format, count] : formats) std::printf(" %u x%u", format, count);
    std::printf("\n");
}

// ---- textures ----------------------------------------------------------------------------------------------------------------
std::map<uint64_t, uint64_t> g_objects;                      // texture handle -> NVNtexture object
struct Texture {
    gfx::Image image;
    VkImageView view = VK_NULL_HANDLE, layers = VK_NULL_HANDLE;
};
std::map<uint64_t, Texture> g_textures;                      // by object
VkSampler g_sampler = VK_NULL_HANDLE;                        // the game's own samplers are not in its memory: all of the world's repeat
VkSampler g_samplers[9] = {};                                // by how a particle's texture goes on: 3 * across + down, each 0 mirrored, 1 again, 2 its edge
std::map<uint64_t, uint32_t> g_wraps;                        // texture handle -> number in g_samplers
uint32_t g_unknown = 0;

template <class T> T field(uint64_t base, uint32_t offset) {
    T v;
    std::memcpy(&v, reinterpret_cast<const void*>(base + offset), sizeof v);
    return v;
}

// The texture's block in its file (nn::gfx, "BRTI") lies right before the NVNtexture object that was made from it.
bool make_texture(uint64_t object, Texture* out) {
    using namespace nvn::be;
    const uint64_t info = object - 0xb0;
    if (!mem::recording_readable(info, 0xb0) || std::memcmp(reinterpret_cast<const void*>(info), "BRTI", 4)) return false;
    static const std::map<uint32_t, int> formats = {
        {0x1a01, NVN_FORMAT_RGBA_DXT1}, {0x1a06, NVN_FORMAT_RGBA_DXT1_SRGB}, {0x1c01, NVN_FORMAT_RGBA_DXT5}, {0x1c06, NVN_FORMAT_RGBA_DXT5_SRGB},
        {0x0201, NVN_FORMAT_R8}, {0x0701, NVN_FORMAT_RGB565}, {0x0901, NVN_FORMAT_RG8}, {0x0b01, NVN_FORMAT_RGBA8}, {0x0b06, NVN_FORMAT_RGBA8_SRGB},
        {0x1205, NVN_FORMAT_RG16F},   // the two heights of the overhead map
        {0x1d01, NVN_FORMAT_RGTC1_UNORM}, {0x1d02, NVN_FORMAT_RGTC1_SNORM}, {0x1e01, NVN_FORMAT_RGTC2_UNORM}, {0x1e02, NVN_FORMAT_RGTC2_SNORM}, {0x2001, NVN_FORMAT_BPTC_UNORM}, {0x2006, NVN_FORMAT_BPTC_UNORM_SRGB}, {0x2d01, NVN_FORMAT_RGBA_ASTC_4x4},
        {0x2d06, NVN_FORMAT_RGBA_ASTC_4x4_SRGB}, {0x3101, NVN_FORMAT_RGBA_ASTC_6x6}, {0x3106, NVN_FORMAT_RGBA_ASTC_6x6_SRGB},
        {0x3401, NVN_FORMAT_RGBA_ASTC_8x8}, {0x3406, NVN_FORMAT_RGBA_ASTC_8x8_SRGB}};
    const auto format = formats.find(field<uint32_t>(info, 0x1c));
    const uint64_t levels = field<uint64_t>(info, 0x70);
    const uint32_t layers = field<uint32_t>(info, 0x30);
    if (format == formats.end() || layers < 1 || layers > 2048 || !mem::recording_readable(levels, 8)) return false;
    nvn::be::Texture t;
    const int32_t depth = field<int32_t>(info, 0x2c);
    if (depth < 1 || depth > 2048 || (depth > 1 && layers > 1)) return false;
    t.b.target = depth > 1 ? NVN_TEXTURE_TARGET_3D : layers > 1 ? NVN_TEXTURE_TARGET_2D_ARRAY : NVN_TEXTURE_TARGET_2D;
    t.b.width = field<int32_t>(info, 0x24);
    t.b.height = field<int32_t>(info, 0x28);
    t.b.depth = layers > 1 ? static_cast<int32_t>(layers) : depth;
    if (depth > 1 || layers > 1) {
        // A packaged volume gives both block height and block depth. The default
        // depth for an unpackaged image can exceed the entire mip chain here.
        std::memcpy(t.b.packaged_layout, reinterpret_cast<const void*>(info + 0x34), sizeof t.b.packaged_layout);
        t.b.has_packaged_layout = true;
    }
    t.b.levels = field<uint16_t>(info, 0x16);
    t.b.format = format->second;
    const TexLayout l = compute_texture_layout(t.b);
    t.mem = reinterpret_cast<uint8_t*>(field<uint64_t>(levels, 0));
    if (!l.valid || !l.block_linear || l.storage_size > field<uint32_t>(info, 0x50) || !mem::recording_readable(reinterpret_cast<uint64_t>(t.mem), l.storage_size))
        return false;
    t.fmt = l.fmt;
    t.levels = l.levels;
    t.layers = l.layers;
    t.storage_size = l.storage_size;
    t.block_height_gobs = l.layout.levels[0].gob_blocks_y;
    PreparedTexture p;
    if (!prepare_texture(t, TexCaps{}, p)) return false;

    gfx::ImageDesc id;
    id.format = p.format;
    id.width = p.level[0].width;
    id.height = p.level[0].height;
    id.depth = p.level[0].depth;
    id.type = depth > 1 ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
    id.mip_levels = p.levels;
    id.array_layers = layers;
    id.create_view = false;
    id.name = "offline texture";
    gfx::Buffer up;
    if (g_dev->create_image(id, &out->image) != VK_SUCCESS ||
        g_dev->create_buffer(p.data.size(), VK_BUFFER_USAGE_TRANSFER_SRC_BIT, gfx::MemoryUse::Upload, &up, "offline upload") != VK_SUCCESS)
        return false;
    std::memcpy(up.mapped, p.data.data(), p.data.size());
    g_dev->flush_buffer(up);
    const bool sent = g_dev->submit_once([&](VkCommandBuffer cb) {
        VkImageMemoryBarrier2 b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        b.dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
        b.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = out->image.image;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, p.levels, 0, layers};
        VkDependencyInfo di = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        di.imageMemoryBarrierCount = 1;
        di.pImageMemoryBarriers = &b;
        vkCmdPipelineBarrier2(cb, &di);
        for (uint32_t i = 0; i < p.levels; ++i) {
            VkBufferImageCopy c = {};
            c.bufferOffset = p.level[i].offset;
            c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, i, 0, layers};
            c.imageExtent = {p.level[i].width, p.level[i].height, p.level[i].depth};
            vkCmdCopyBufferToImage(cb, up.buffer, out->image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
        }
        b.srcStageMask = b.dstStageMask;
        b.srcAccessMask = b.dstAccessMask;
        b.dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
        b.dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
        b.oldLayout = b.newLayout;
        b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        vkCmdPipelineBarrier2(cb, &di);
    });
    g_dev->destroy_buffer(up);
    const auto channel = [&](uint32_t i) {   // 0: zero, 1: one, 2 to 5: r to a
        const uint8_t c = field<uint8_t>(info, 0x58 + i);
        return c < 2 ? static_cast<VkComponentSwizzle>(VK_COMPONENT_SWIZZLE_ZERO + c) : static_cast<VkComponentSwizzle>(VK_COMPONENT_SWIZZLE_R + std::min(c - 2, 3));
    };
    VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = out->image.image;
    vi.viewType = depth > 1 ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D;
    vi.format = p.format;
    vi.components = {channel(0), channel(1), channel(2), channel(3)};
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, p.levels, 0, 1};
    if (!sent || vkCreateImageView(g_dev->device(), &vi, nullptr, &out->view) != VK_SUCCESS) return false;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;             // for a crowd
    vi.subresourceRange.layerCount = layers;
    return depth > 1 || vkCreateImageView(g_dev->device(), &vi, nullptr, &out->layers) == VK_SUCCESS;
}

own::Picture texture(uint64_t handle) {
    const auto object = g_objects.find(handle);
    if (object == g_objects.end()) return {};
    const auto [it, added] = g_textures.try_emplace(object->second);
    if (added && !make_texture(object->second, &it->second) && ++g_unknown <= 8 && mem::recording_readable(object->second - 0xb0, 0xb0))
        std::printf("texture %llx: no picture, format 0x%x\n", static_cast<unsigned long long>(object->second), field<uint32_t>(object->second - 0xb0, 0x1c));
    if (it->second.image.extent.depth > 1) return {VK_NULL_HANDLE, g_sampler, 1, 0, it->second.view};
    const auto wrap = g_wraps.find(handle);
    return {it->second.view, wrap == g_wraps.end() ? g_sampler : g_samplers[wrap->second], 1, 0, VK_NULL_HANDLE, it->second.layers};
}

// The snapshot contains guest memory only, so the cubes that the game's graphics card makes are not in it. NXRT_OWN_PROBE is a file with those of a
// capture of the same view; without it <snapshot without .snap>.probe is taken if it is there. It starts with four numbers: "NXPR", 1, how many cubes follow, 0. Each has the game's handle (64 bits), its edge and its
// levels, and then the levels from the largest, each with its faces in Vulkan's order, RGBA16F without gaps. The first is the diffuse light of
// the whole place, whatever its handle. A file without that start is the largest level of that cube alone.
std::map<uint32_t, gfx::Image> g_probes;   // by the texture's number, 0: the first
uint64_t g_first_probe = 0;
VkImageView probe(uint64_t handle) {
    const auto i = g_probes.find(handle == g_first_probe ? 0 : static_cast<uint32_t>(handle & 0xfffff));
    return i == g_probes.end() ? VK_NULL_HANDLE : i->second.view;
}

bool add_probe(uint32_t number, uint32_t edge, uint32_t levels, const std::vector<char>& data) {
    gfx::ImageDesc id;
    id.name = "offline cube";
    id.usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    id.flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    id.array_layers = 6;
    id.mip_levels = levels;
    id.width = id.height = edge;
    id.format = VK_FORMAT_R16G16B16A16_SFLOAT;
    gfx::Buffer up;
    if (g_probes.count(number)) return true;
    if (g_dev->create_image(id, &g_probes[number]) != VK_SUCCESS ||
        g_dev->create_buffer(data.size(), VK_BUFFER_USAGE_TRANSFER_SRC_BIT, gfx::MemoryUse::Upload, &up, "offline cube") != VK_SUCCESS || !up.mapped) return false;
    std::memcpy(up.mapped, data.data(), data.size());
    g_dev->flush_buffer(up);
    const bool ok = g_dev->submit_once([&](VkCommandBuffer cb) {
        VkImageMemoryBarrier2 b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
        b.image = g_probes[number].image;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, levels, 0, 6};
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        VkDependencyInfo dep = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dep.imageMemoryBarrierCount = 1;
        dep.pImageMemoryBarriers = &b;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
        b.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier2(cb, &dep);
        VkDeviceSize at = 0;
        for (uint32_t l = 0; l < levels; ++l) {
            const uint32_t side = std::max(edge >> l, 1u);
            VkBufferImageCopy copy = {};
            copy.bufferOffset = at;
            copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l, 0, 6};
            copy.imageExtent = {side, side, 1};
            vkCmdCopyBufferToImage(cb, up.buffer, b.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
            at += VkDeviceSize{48} * side * side;
        }
        b.oldLayout = b.newLayout;
        b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        b.srcStageMask = b.dstStageMask;
        b.srcAccessMask = b.dstAccessMask;
        b.dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        b.dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
        vkCmdPipelineBarrier2(cb, &dep);
    });
    g_dev->destroy_buffer(up);
    return ok;
}

bool load_probe(const char* file) {
    std::ifstream in(file, std::ios::binary | std::ios::ate);
    const auto size = static_cast<std::streamoff>(in.tellg());
    if (size <= 0) return false;
    in.seekg(0);
    const auto read = [&](void* to, size_t bytes) { return static_cast<bool>(in.read(static_cast<char*>(to), static_cast<std::streamsize>(bytes))); };
    std::vector<char> data;
    std::array<uint32_t, 4> head = {};
    if (size >= 16 && read(head.data(), sizeof head) && head[0] == 0x5250584e) {
        if (head[1] != 1 || !head[2] || head[2] > 64) return false;
        for (uint32_t i = 0; i < head[2]; ++i) {
            uint64_t handle = 0;
            uint32_t shape[2] = {}, bytes = 0;
            if (!read(&handle, sizeof handle) || !read(shape, sizeof shape) || !shape[0] || shape[0] > 1024 || !shape[1] || shape[1] > 11 || !(shape[0] >> (shape[1] - 1))) return false;
            for (uint32_t l = 0; l < shape[1]; ++l) bytes += 48 * (shape[0] >> l) * (shape[0] >> l);
            data.resize(bytes);
            if (!read(data.data(), bytes) || !add_probe(i ? static_cast<uint32_t>(handle & 0xfffff) : 0, shape[0], shape[1], data)) return false;
        }
        return true;
    }
    const auto edge = static_cast<uint32_t>(std::sqrt(static_cast<double>(size) / 48));
    if (edge > 512 || std::streamoff{48} * edge * edge != size) return false;
    data.resize(static_cast<size_t>(size));
    in.seekg(0);
    return read(data.data(), data.size()) && add_probe(0, edge, 1, data);
}

double ms_since(std::chrono::steady_clock::time_point t) { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count(); }
}  // namespace

// OWN_OFFLINE_CUBES, with [gfx] own_light_cubes: how far each of our light cubes is from the one in the file. All in three colours: the mean of the file's
// level, how far ours is off on the whole, and the mean and the largest difference of a texel, these as shares of the mean.
// OWN_OFFLINE_CUBES_DRIFT=one or all: the light in the rooms changes with each frame, so that one room is made anew in it, or all of them.
static bool compare_cubes(const own::LightCubeMaker& ours, uint64_t handle, const char* what) {
    const auto i = g_probes.find(handle == g_first_probe ? 0 : static_cast<uint32_t>(handle & 0xfffff));
    const gfx::Image* const made = ours.image(handle);
    if (!made || i == g_probes.end()) {
        std::printf("cube %05x %s: %s\n", static_cast<uint32_t>(handle & 0xfffff), what, made ? "not in the file" : "not made");
        return false;
    }
    const gfx::Image* const both[] = {made, &i->second};
    const uint32_t levels = std::min(made->mip_levels, i->second.mip_levels), edge = made->extent.width;
    if (edge != i->second.extent.width) return std::printf("cube %s: %u and %u texels wide\n", what, edge, i->second.extent.width), false;
    VkDeviceSize bytes = 0;
    for (uint32_t l = 0; l < levels; ++l) bytes += VkDeviceSize{edge >> l} * (edge >> l) * 6 * 8;
    gfx::Buffer back;
    if (g_dev->create_buffer(2 * bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, gfx::MemoryUse::Readback, &back, "offline cubes") != VK_SUCCESS || !back.mapped) return false;
    g_dev->submit_once([&](VkCommandBuffer cb) {
        VkDeviceSize at = 0;
        for (const gfx::Image* image : both) {
            const auto turn = [&](VkImageLayout from, VkImageLayout to) {
                VkImageMemoryBarrier2 b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
                b.image = image->image;
                b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, VK_REMAINING_MIP_LEVELS, 0, 6};
                b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                b.oldLayout = from;
                b.newLayout = to;
                b.srcStageMask = b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
                b.srcAccessMask = b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
                VkDependencyInfo di = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
                di.imageMemoryBarrierCount = 1;
                di.pImageMemoryBarriers = &b;
                vkCmdPipelineBarrier2(cb, &di);
            };
            turn(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
            for (uint32_t l = 0; l < levels; ++l) {
                VkBufferImageCopy copy = {};
                copy.bufferOffset = at;
                copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, l, 0, 6};
                copy.imageExtent = {edge >> l, edge >> l, 1};
                vkCmdCopyImageToBuffer(cb, image->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, back.buffer, 1, &copy);
                at += VkDeviceSize{edge >> l} * (edge >> l) * 6 * 8;
            }
            turn(VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }
    });
    g_dev->invalidate_buffer(back);
    const auto value = [](uint16_t h) {
        const int e = h >> 10 & 31, m = h & 1023;
        const double v = e ? std::ldexp(m + 1024.0, e - 25) : std::ldexp(static_cast<double>(m), -24);
        return h >> 15 ? -v : v;
    };
    const auto* a = static_cast<const uint16_t*>(back.mapped);
    const uint16_t* b = a + bytes / 2;
    for (uint32_t l = 0; l < levels; ++l) {
        const size_t n = size_t{edge >> l} * (edge >> l) * 6;
        double mean = 0, whole = 0, step = 0, most = 0;
        for (size_t t = 0; t < n; ++t, a += 4, b += 4)
            for (int k = 0; k < 3; ++k) {
                const double x = value(a[k]), y = value(b[k]);
                mean += y;
                whole += x - y;
                step += std::abs(x - y);
                most = std::max(most, std::abs(x - y));
            }
        const double by = std::max(mean, 1e-12);
        std::printf("cube %05x %s level %u: mean %.5g, on the whole %+.3f %%, texel mean %.3f %%, largest %.2f %%\n", static_cast<uint32_t>(handle & 0xfffff), what, l, mean / static_cast<double>(3 * n),
                    100 * whole / by, 100 * step / by, 100 * most * static_cast<double>(3 * n) / by);
    }
    g_dev->destroy_buffer(back);
    return true;
}

// NXRT_OWN_OFFLINE_CAMERA, "x y z tx ty tz": the picture is taken from x y z towards tx ty tz, with the lens of the snapshot's camera. The game left
// out what its own camera did not see, so only a part of the world is there.
static bool look_from(const char* text, own::Scene& s) {
    struct V { float x, y, z; };
    const auto dot = [](V a, V b) { return a.x * b.x + a.y * b.y + a.z * b.z; };
    const auto cross = [](V a, V b) { return V{a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; };
    const auto unit = [&](V a) { const float l = std::sqrt(dot(a, a)); return V{a.x / l, a.y / l, a.z / l}; };
    V to, target;
    if (std::sscanf(text, "%f %f %f %f %f %f", &to.x, &to.y, &to.z, &target.x, &target.y, &target.z) != 6) return false;
    float* m = s.view_projection;
    own::FrameUniforms u{};
    std::memcpy(u.clip, m, sizeof u.clip);
    const auto rays = own::view_rays(u);
    const auto eye = [&](int k) { return -m[3] * rays.right[k] - m[7] * rays.up[k] - m[15] * rays.middle[k]; };
    const V from = {eye(0), eye(1), eye(2)}, up = {0, 1, 0};
    // The two cameras' axes: ahead, aside, up. A point is turned from the new ones into the old ones.
    const V ahead = unit({m[12], m[13], m[14]}), aside = unit(cross(ahead, up)), over = cross(aside, ahead);
    const V ahead2 = unit({target.x - to.x, target.y - to.y, target.z - to.z}), aside2 = unit(cross(ahead2, up)), over2 = cross(aside2, ahead2);
    for (int r = 0; r < 4; ++r) {
        float* row = m + 4 * r;
        const V old = {row[0], row[1], row[2]};
        const float a = dot(old, ahead), b = dot(old, aside), c = dot(old, over);
        const V now = {a * ahead2.x + b * aside2.x + c * over2.x, a * ahead2.y + b * aside2.y + c * over2.y, a * ahead2.z + b * aside2.z + c * over2.z};
        row[3] += dot(old, from) - dot(now, to);
        row[0] = now.x;
        row[1] = now.y;
        row[2] = now.z;
    }
    return true;
}

// Reads of a piece of the game's memory, while somebody counts them.
struct Watched {
    std::atomic<uint64_t> from{0}, bytes{0}, reads{0}, nearest{UINT64_MAX};
    std::thread::id filler;                  // the thread that may read it: it fills the ticket
    void see(uint64_t at, uint64_t n) {
        const uint64_t f = from.load(std::memory_order_relaxed);
        if (at >= f + bytes.load(std::memory_order_relaxed) || at + n <= f) return;
        if (std::this_thread::get_id() == filler) return;      // asked last: a reading makes 100,000 reads, and asked at each of them it took 0.16 ms of the times
        reads.fetch_add(1, std::memory_order_relaxed);
        for (uint64_t l = nearest.load(), d = at < f ? 0 : at - f; d < l && !nearest.compare_exchange_weak(l, d);) {}
    }
};
Watched g_stack, g_ring;

// The game gives memory back while it is read: at the read that this counts down to, the page that is about to be read goes away. Below 0: never.
std::atomic<int64_t> g_gone_at{-1};
std::atomic<void*> g_gone{nullptr};
void take_away(uint64_t at) {
    if (at < mem::kAliasBase) return;                        // a copy of ours, not the game's
    if (g_gone_at.load(std::memory_order_relaxed) < 0 || g_gone_at.fetch_sub(1, std::memory_order_relaxed)) return;
    void* page = reinterpret_cast<void*>(at & ~uint64_t{4095});
    DWORD before;
    if (VirtualProtect(page, 4096, PAGE_NOACCESS, &before)) g_gone = page;
}
// The thread of [gfx] own_reading_thread does not read what covers hidden ground (own_read_frame).
own::FrameScene without_cover(own::FrameScene s) {
    if (!s.world || !s.world->sight) return s;
    auto world = std::make_shared<own::Scene>(*s.world);
    world->sight = nullptr;
    s.world = std::move(world);
    return s;
}
// How many of the picture's settings two readings of one snapshot differ in, and their names. Not what counts the readings themselves, and not how far the
// particles are that we move ourselves.
uint32_t settings_differ(const own::Effects& a, const own::Effects& b, std::string& where) {
    uint32_t n = 0;
    const auto one = [&](const char* name, bool same) {
        if (same) return;
        ++n;
        where += std::string(where.empty() ? "" : ", ") + name;
    };
    own::Exposure eye = b.exposure;
    eye.clock = a.exposure.clock;
    eye.step = a.exposure.step;
    eye.starts = a.exposure.starts;
    one("view", a.view == b.view);
    one("exposure", a.exposure == eye);
    one("lens", a.lens == b.lens);
    one("shutter", a.shutter == b.shutter);
    one("streaks", a.streaks == b.streaks);
    one("soften", a.soften == b.soften);
    one("time back", a.time_back == b.time_back);
    one("bloom", a.bloom == b.bloom);
    one("soft glow", a.soft_glow == b.soft_glow);
    one("glow over people", a.people_glow == b.people_glow);
    one("haze", a.haze == b.haze);
    one("grade", a.grade == b.grade);
    one("old photo", a.old_photo == b.old_photo);
    one("negative", a.negative == b.negative);
    one("painting", a.painting == b.painting);
    one("tone", a.tone == b.tone);
    one("sharpness", a.sharpness == b.sharpness && a.glow_as_drawn == b.glow_as_drawn);
    one("fog", a.fog == b.fog);
    one("height fog", a.height_fog == b.height_fog);
    one("wash", a.wash == b.wash);
    one("edges", a.edges == b.edges);
    one("sky rim", a.rim == b.rim);
    const own::Sky &s = a.sky, &t = b.sky;
    const auto glow = [](const auto& p, const auto& q) { return p == q || (p && q && p->texels == q->texels); };
    one("sky", s.ramp == t.ramp && s.around == t.around && std::ranges::equal(s.sun_direction, t.sun_direction) && s.sun_size == t.sun_size && std::ranges::equal(s.sun_color, t.sun_color) &&
               std::ranges::equal(s.glow_gain, t.glow_gain) && s.saturation == t.saturation && std::ranges::equal(s.glow_stops, t.glow_stops) &&
               std::ranges::equal(s.glow_height, t.glow_height) && s.partly == t.partly && s.unread == t.unread);
    one("light around the sun", glow(s.glow[0], t.glow[0]) && glow(s.glow[1], t.glow[1]));
    one("moon", s.moon == t.moon);
    one("clouds", s.clouds == t.clouds);
    one("particles at all", !a.particles == !b.particles);
    if (!a.particles || !b.particles) return n;
    const own::Particles &p = *a.particles, &q = *b.particles;
    one("particle kinds", p.kinds.size() == q.kinds.size() && p.meshes.size() == q.meshes.size() && p.left_out == q.left_out && std::ranges::equal(p.effect_color, q.effect_color));
    const auto rows = [&](const std::vector<own::ParticleEmitter>& x, const std::vector<own::ParticleEmitter>& y) {
        return std::ranges::equal(x, y, [&](const own::ParticleEmitter& e, const own::ParticleEmitter& f) {
            const bool moved = e.move != own::kNoMove;
            if (e.kind != f.kind || e.mesh != f.mesh || moved != (f.move != own::kNoMove) || e.bands != f.bands || e.pass != f.pass || e.fade != f.fade || e.fades_near != f.fades_near ||
                e.name != f.name || e.on_screen != f.on_screen || !std::ranges::equal(e.size, f.size) || !std::ranges::equal(e.pull, f.pull) ||
                std::memcmp(e.color, f.color, sizeof e.color) || std::memcmp(&e.axes, &f.axes, sizeof e.axes))
                return false;
            if (moved) return true;
            if (e.count != f.count || size_t{e.first} + e.count > p.particles.size() || size_t{f.first} + f.count > q.particles.size()) return false;
            for (uint32_t i = 0; i < e.count; ++i) {
                own::Particle v = p.particles[e.first + i], w = q.particles[f.first + i];
                v.axes = w.axes = 0;          // where they are in a list
                if (std::memcmp(&v, &w, sizeof v)) return false;
            }
            return true;
        });
    };
    one("particles", rows(p.emitters, q.emitters));
    one("marks on surfaces", rows(p.marks, q.marks));
    return n;
}
void give_back() {
    DWORD before;
    g_gone_at = -1;
    if (void* page = g_gone.exchange(nullptr)) VirtualProtect(page, 4096, PAGE_READONLY, &before);
}

// The game moves every fit as the camera turns. A frozen snapshot does
// not. Translate the orthographic fits with their centres, preserving the
// captured sun direction, view offsets and per-place split settings.
static void follow_camera(own::Scene& moved, const own::Scene& base) {
    auto& sun = moved.sun;
    if (sun.count < 2 || sun.count > 5 || sun.texel[0] == 0) return;
    own::FrameUniforms u{};
    std::memcpy(u.clip, moved.view_projection, sizeof u.clip);
    const auto rays = own::view_rays(u);
    const auto* v = base.view_projection;
    for (uint32_t i = 0; i < sun.count; ++i) {
        float* fit = sun.clip[i];
        float from[3]{};
        if (i + 1 < sun.count) std::copy_n(sun.sphere[i], 3, from);
        else {
            // The last square has no receiver sphere. Invert its orthogonal rows.
            for (int r = 0; r < 3; ++r) {
                const auto* row = fit + r * 4;
                const float l2 = row[0]*row[0] + row[1]*row[1] + row[2]*row[2];
                if (!(l2 > 0)) return;
                const float a = ((r == 2 ? 0.5f : 0) - row[3]) / l2;
                for (int j = 0; j < 3; ++j) from[j] += a * row[j];
            }
        }
        float at[4]{}, delta[3]{};
        for (int r : {0, 1, 3}) {
            at[r] = v[4*r+3] - u.clip[4*r+3];
            for (int j = 0; j < 3; ++j) at[r] += (v[4*r+j] - u.clip[4*r+j]) * from[j];
        }
        for (int j = 0; j < 3; ++j) {
            delta[j] = at[0] * rays.right[j] + at[1] * rays.up[j] + at[3] * rays.middle[j];
            if (i + 1 < sun.count) sun.sphere[i][j] += delta[j];
        }
        for (int r = 0; r < 3; ++r)
            for (int j = 0; j < 3; ++j) fit[4*r+3] -= delta[j] * fit[4*r+j];
    }
}

// The view gives one distant map a frame its new fit. The others keep what they had in the frame before.
static void take_turns(own::SunLayout& sun, const own::SunLayout& before, int frame) {
    const uint32_t first = std::max(2u, sun.rotate_from);
    if (before.count != sun.count || first >= sun.count) return;
    for (uint32_t i = first; i < sun.count; ++i) {
        if (i == first + static_cast<uint32_t>(frame) % (sun.count - first)) continue;
        std::copy_n(before.clip[i], 12, sun.clip[i]);
        if (i < std::size(sun.sphere)) std::copy_n(before.sphere[i], 4, sun.sphere[i]);
    }
}

int main(int argc, char** argv) {
    if (argc != 3 && argc != 5 && argc != 7 && argc != 8) {
        std::fprintf(stderr, "own_offline <snapshot> <picture.png> [width height [render_width render_height [step]]]\n");
        return 2;
    }
    const uint32_t width = argc >= 5 ? std::atoi(argv[3]) : 1920, height = argc >= 5 ? std::atoi(argv[4]) : 1080;
    if (!std::getenv("NXRT_GFX_OWN_RENDERER")) _putenv_s("NXRT_GFX_OWN_RENDERER", "1");
    if (!std::getenv("NXRT_GFX_OWN_LOUD_GAPS")) _putenv_s("NXRT_GFX_OWN_LOUD_GAPS", "1");   // a texture that a shader reads without one being there is magenta
    if (!std::getenv("NXRT_NVN_BC7_CACHE")) _putenv_s("NXRT_NVN_BC7_CACHE", (std::filesystem::absolute(argv[2]).parent_path() / "bc7_cache").string().c_str());
    nxrt_register_game_ObeliskChamber_core();                      // the console: how its textures are laid out
    own::configure();
    games::ObeliskChamber::detail_corners = config_get_bool("fefw", "ambient_occlusion", true);
    std::string err;
    snapshot::Registers regs;
    if (!snapshot::map(argv[1], &regs, &err)) { std::fprintf(stderr, "%s: %s\n", argv[1], err.c_str()); return 1; }

    games::ObeliskChamber::g_build.own = games::ObeliskChamber::own_snapshot_table(regs.pc);
    if (!games::ObeliskChamber::g_build.own) { std::fprintf(stderr, "Unknown depth hook in snapshot\n"); return 1; }

    // The read-only snapshot stays mapped for the whole process. Check each whole 64 KiB unit once.
    games::ObeliskChamber::own_read::KnownBoneBoxes::most = UINT32_MAX;        // there is only one frame, which has them all
    games::ObeliskChamber::own_read::snapshot_span = [](uint64_t a, uint64_t bytes) {
        g_stack.see(a, bytes);
        g_ring.see(a, bytes);
        take_away(a);
        static uint8_t readable[1u << 20] = {};
        const uint64_t page = (a - mem::kMainBase) >> 16;
        const uint64_t end = (a + bytes - 1 - mem::kMainBase) >> 16;
        if (page >= sizeof readable || end >= sizeof readable) return mem::recording_readable(a, bytes);
        for (auto i = page; i <= end; ++i) {
            if (readable[i]) continue;
            if (!mem::recording_readable(mem::kMainBase + (i << 16), 65536)) return mem::recording_readable(a, bytes);
            readable[i] = 1;
        }
        return true;
    };
    games::ObeliskChamber::own_read::own_texture_seen = [](uint64_t handle, uint64_t object) { g_objects[handle] = object; };
    games::ObeliskChamber::own_read::own_wrap_seen = [](uint64_t handle, uint8_t across, uint8_t down) {
        if (across < 3 && down < 3) g_wraps[handle] = 3u * across + down;
    };
    ::Ctx ctx = {};
    std::memcpy(ctx.x, regs.x, sizeof regs.x);
    // The functions that run the graph keep it and its argument on the stack.
    games::ObeliskChamber::own_read::Reader stack;
    const uint64_t of_graph = stack.ptr(regs.x[31], 0x48), its_argument = stack.ptr(regs.x[31], 0x58);
    const auto graph_start = [&] {
        if (stack.ok && own::part_enabled("effects")) games::ObeliskChamber::own_read::own_read_effects(of_graph, its_argument);
    };
    const auto read = [&] {
        graph_start();
        games::ObeliskChamber::own_read::own_read_frame(ctx, games::ObeliskChamber::own_read::own_given(ctx), nullptr, true);
    };
    {
        using namespace games::ObeliskChamber;
        own_read::Reader r;
        const own_read::Addr graph = r.ptr(regs.x[31], 0x48);
        {
            const auto log = std::make_unique<own_steps::Log>();
            const auto picture = std::make_unique<own_steps::Picture>();
            const auto t0 = std::chrono::steady_clock::now();
            for (int i = 0; i < 100; ++i)        // as with [gfx] own_step_log: the first one is told, the others go on as it does
                if (own_steps::read(graph, r.ptr(regs.x[31], 0x58), *picture)) log->add(*picture, [](const std::string& line) { std::printf("%s\n", line.c_str()); });
                else std::printf("steps: not readable\n");
            std::printf("steps: %.1f us a picture\n", std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count() / 100);
        }
        const auto look = std::make_unique<own_graph::Look>();
        own_graph::Plan plan = own_graph::plan(graph, *look);
        const auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < 100; ++i) plan = own_graph::plan(graph, *look);
        const double plan_us = ms_since(t0) * 10;
        size_t run = 0, same = 0;
        const auto t1 = std::chrono::steady_clock::now();
        for (size_t n = 0; n < look->passes(); ++n) {
            if (!look->runs(n)) continue;
            const own_read::Addr node = r.ptr(r.ptr(graph, 48), n * 8);
            ++run;
            const uint32_t pass = own_graph::offset(r.ptr(r.ptr(node, 0), 24));
            const bool as_planned = look->same(n, node, pass);
            same += as_planned;
            if (!as_planned) std::printf("pass %zu, %s (main+0x%x), is not as it was looked at\n", n, own_graph::pass_name(pass), pass);
        }
        const double same_us = ms_since(t1) * 1000;
        constexpr const char* kWhy[] = {"yes", "no scene", "not readable", "a pass that cannot be followed", "more than one view", "a pass after the finished picture", "a pass that hides ground",
                                        "the game uses its scene", "a pass that seems to use nothing", "changed"};
        static_assert(std::size(kWhy) == static_cast<size_t>(own_graph::Plan::Why::Changed) + 1 && static_cast<int>(own_graph::Plan::Why::HiddenGround) == 6);
        const auto by = [](uint32_t pass) { return pass ? own_graph::pass_name(pass) : ""; };
        std::printf("the graph: our picture may go in: %s %s; the game's scene can be left out: %s %s; %u view(s), first pass not known 0x%x; %zu of %zu passes as planned; "
                    "looked at in %.1f us, compared in %.1f us\n", kWhy[static_cast<int>(plan.picture)], by(plan.after), kWhy[static_cast<int>(plan.scene)], by(plan.user),
                    plan.views, plan.unknown[0], same, run, plan_us, same_us);
    }
    read();                                                   // once more for the time without disk reads
    own::collect();
    // Listing the snapshot's textures is work only the first read needs. The game has its own texture pool.
    games::ObeliskChamber::own_read::own_texture_seen = nullptr;
    games::ObeliskChamber::own_read::own_wrap_seen = nullptr;
    constexpr int repeats = 32;
    uint64_t caster_time = 0;
    auto t = std::chrono::steady_clock::now();
    for (int i = 0; i < repeats; ++i) {
        if (i) own::collect();
        read();
        caster_time += games::ObeliskChamber::own_read::caster_ns;
    }
    const double read_ms = ms_since(t) / repeats;
    std::printf("read over %d frames: %.3f ms in sun lists, %.3f ms total (fixed mappings)\n", repeats, caster_time * 1e-6 / repeats, read_ms);
    const auto scene = own::collect();
    if (!scene || !scene->world) { std::fprintf(stderr, "no scene could be read (registers taken at 0x%llx)\n", static_cast<unsigned long long>(regs.pc)); return 1; }

    // OWN_OFFLINE_APART: the same scene three times more, by the thread of [gfx] own_reading_thread. It must not look at what is gone by then: the stack of the
    // functions that called the pass, and the ring of blocks that the game's draw step turns on before it presents.
    if (std::getenv("OWN_OFFLINE_APART")) {
        using namespace games::ObeliskChamber::own_read;
        const uint64_t kSharedRing = games::ObeliskChamber::own_addresses().kGraphics, kRingOf = 0x4140;
        Reader r;
        for (const std::string& place : places_in_use(r.ptr(kMain, kSharedRing))) std::printf("place: %s\n", place.c_str());
        g_ring.from = r.ptr(r.ptr(r.ptr(kMain, kSharedRing), kRingOf), 0);
        g_stack.from = regs.x[31];
        g_stack.filler = g_ring.filler = std::this_thread::get_id();
        if (scene->world->sight) std::printf("read apart: the cover over hidden ground is read by the caller only, and not compared\n");
        for (int i = 0; i < 3; ++i) {
            g_stack.bytes = Ticket::kCallers;    // before the other thread can begin
            g_ring.bytes = r.ok ? 24 : 0;
            const auto t0 = std::chrono::steady_clock::now();
            const auto apart = own_read_apart(ctx, own_given(ctx));
            const double given = ms_since(t0);
            own::finish_readings(false);
            g_stack.bytes = g_ring.bytes = 0;
            if (!apart) { std::printf("read apart: the stack is not as expected\n"); break; }
            std::string where;
            const uint32_t n = own::differences(without_cover(*scene), apart->scene, where);
            std::printf("read apart: given in %.3f ms, over after %.3f ms, %u differences%s%s\n", given, ms_since(t0), n, n ? ": " : "", where.c_str());
        }
        own::stop_readings();
        std::printf("read apart: %llu reads of the callers' stack (nearest +0x%llx), %llu of the shared ring%s\n", static_cast<unsigned long long>(g_stack.reads.load()),
                    static_cast<unsigned long long>(g_stack.nearest.load()), static_cast<unsigned long long>(g_ring.reads.load()), r.ok ? "" : " (not found)");
    }
    // OWN_OFFLINE_FAULTS=n: n readings, the settings on this thread and the scene on that one, each with a page that goes away at another place. The whole scene is lost then, or it is the same as ever
    // (nothing of the page was needed), and the next reading is right again.
    bool faulty = false;
    if (const char* rounds = std::getenv("OWN_OFFLINE_FAULTS")) {
        using namespace games::ObeliskChamber::own_read;
        const auto read_once = [&](int64_t gone_at) {
            g_gone_at = gone_at;
            graph_start();
            const auto apart = own_read_apart(ctx, own_given(ctx));
            own::finish_readings(false);
            return apart;
        };
        // The settings are read anew each time, so they are compared by what is in them.
        const auto differ = [](const own::FrameScene& a, own::FrameScene b, std::string& where) {
            std::string what;
            const uint32_t n = a.effects && b.effects ? settings_differ(*a.effects, *b.effects, what) : 0;
            if (a.effects && b.effects) b.effects = a.effects;
            const uint32_t of_the_rest = own::differences(without_cover(a), b, where);
            where += what;
            return of_the_rest + n;
        };
        constexpr int64_t kNever = int64_t{1} << 40;
        (void)read_once(kNever);
        const int64_t reads = kNever - g_gone_at;
        const int n = std::max(std::atoi(rounds), 1);
        int lost = 0, same = 0, in_part = 0, wrong_after = 0, not_begun = 0;
        for (int i = 0; i < n; ++i) {
            read();                                           // the picture's settings only count for a while
            const auto right = own::collect();
            const auto broken = read_once(reads * i / n);     // what the graph's start or the ticket lacks shows in the scene too
            const bool was_there = g_gone != nullptr;
            give_back();
            std::string where;
            if (!broken) ++not_begun;                         // the ticket itself could not be filled
            else if (!broken->scene.world) ++lost;
            else if (!differ(*right, broken->scene, where)) ++same;
            else if (++in_part <= 5) std::printf("faults: %d of %d, a scene in part: %s\n", i, n, where.c_str());
            if (!was_there) std::printf("faults: %d of %d, nothing went away\n", i, n);
            where.clear();
            const auto after = read_once(-1);
            if ((!after || differ(*right, after->scene, where)) && ++wrong_after <= 5) std::printf("faults: %d of %d, the next one is not right: %s\n", i, n, where.c_str());
        }
        own::stop_readings();
        std::printf("faults: %d readings of %lld reads each: %d lost, %d the same, %d not begun, %d in part, %d wrong afterwards\n", n, static_cast<long long>(reads), lost, same,
                    not_begun, in_part, wrong_after);
        faulty = in_part || wrong_after;
    }
    {
        own::FrameUniforms seen{};
        std::memcpy(seen.clip, scene->world->view_projection, sizeof seen.clip);
        const auto rays = own::view_rays(seen);
        const auto place = [&](int k) { return -seen.clip[3] * rays.right[k] - seen.clip[7] * rays.up[k] - seen.clip[15] * rays.middle[k]; };
        std::printf("camera: at %.2f %.2f %.2f, looks along %.3f %.3f %.3f\n", place(0), place(1), place(2), seen.clip[12], seen.clip[13], seen.clip[14]);
    }
    if (std::getenv("OWN_OFFLINE_MESHES")) list_meshes(*scene);
    if (faulty) return 1;                                     // a page that goes away must not leave a scene in part
    if (std::getenv("OWN_OFFLINE_NO_PICTURE")) return 0;      // only reading: no graphics card is needed

    gfx::DeviceDesc dd;
    // Streamline does not start with the validation layer's extension.
    dd.validation = !std::getenv("OWN_OFFLINE_NO_VALIDATION") && (argc < 7 || nvn::be::dlss_choice().upscaler != render_status::Backend::Dlss);
    dd.headless = 1;
    auto dev = gfx::Device::create(dd, &err);
    if (!dev) { std::fprintf(stderr, "device: %s\n", err.c_str()); return 1; }
    g_dev = dev.get();
    gfx::RendererDesc rd;
    rd.headless_width = width;
    rd.headless_height = height;
    auto rend = gfx::Renderer::create(*dev, rd, &err);
    nvn::be::PresentPass pass;
    own::Renderer own;
    VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.magFilter = si.minFilter = VK_FILTER_LINEAR;
    si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    si.maxLod = VK_LOD_CLAMP_NONE;
    const char* sharp = std::getenv("OWN_OFFLINE_ANISOTROPY");
    si.maxAnisotropy = static_cast<float>(sharp ? std::clamp(std::atoi(sharp), 1, 16) : 2);
    si.anisotropyEnable = si.maxAnisotropy > 1 && dev->features().sampler_anisotropy;
    const double anisotropy = si.anisotropyEnable ? si.maxAnisotropy : 1;      // printed with the results: times with another value are not comparable
    g_sampler = own::make_sampler(dev->device(), si);
    for (uint32_t i = 0; i < 9; ++i) {
        constexpr VkSamplerAddressMode kModes[3] = {VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT, VK_SAMPLER_ADDRESS_MODE_REPEAT, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
        si.addressModeU = kModes[i / 3];
        si.addressModeV = kModes[i % 3];
        if (!(g_samplers[i] = own::make_sampler(dev->device(), si))) return 1;
    }
    bool ok = g_sampler && rend && pass.init(*dev, rend->format()) && own.init(*dev, probe);
    const char* asked = std::getenv("NXRT_OWN_PROBE");
    const std::string beside = std::filesystem::path(argv[1]).replace_extension(".probe").string();
    const std::string cubes = asked ? asked : std::filesystem::exists(beside) ? beside : "";
    if (!cubes.empty() && !load_probe(cubes.c_str())) {
        std::fprintf(stderr, "could not load the light cubes %s\n", cubes.c_str());
        ok = false;
    }
    std::vector<uint8_t> px;
    uint32_t w = 0, h = 0;
    double record_ms = 0;
    std::vector<double> record_times;
    const bool top_first = !std::getenv("OWN_OFFLINE_BOTTOM_FIRST");
    // Optional cache exercise on the fixed snapshot lists: translate 10 units while yawing 90 degrees.
    const bool cold = std::getenv("OWN_OFFLINE_CUT") != nullptr;
    const bool turn = std::getenv("NXRT_OWN_TURN") != nullptr;
    uint32_t shadow_maps = 0, shadow_draws = 0, copies = 0;
    uint64_t world_triangles = 0;
    own::Smoothing smoothing;
    if (argc >= 7) {
        const auto choice = nvn::be::dlss_choice();
        smoothing = {choice.upscaler, {static_cast<uint32_t>(std::atoi(argv[5])), static_cast<uint32_t>(std::atoi(argv[6]))}, choice.history_weight, choice.sharpness};
    }
    const char* const stride = argc == 8 ? argv[7] : std::getenv("OWN_OFFLINE_STEP");
    const float step = stride ? static_cast<float>(std::atof(stride)) : 0.0f;
    int frames = turn ? 300 : argc >= 7 ? 96 : 8;      // more than there are slots, and enough for the smoothing
    // A longer fixed-view run lets the GPU reach a steady clock before the timed half.
    if (const char* n = std::getenv("OWN_OFFLINE_FRAMES"); n && !turn) frames = std::clamp(std::atoi(n), frames, 4096);
    VkQueryPoolCreateInfo qi = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
    qi.queryCount = 2 * static_cast<uint32_t>(frames);
    VkQueryPool times = VK_NULL_HANDLE;
    ok = ok && vkCreateQueryPool(dev->device(), &qi, nullptr, &times) == VK_SUCCESS;
    own::FrameScene now = *scene;
    // NXRT_OWN_OFFLINE_CROWDS, addresses in hexadecimal: crowds that sleep in the snapshot, which the game's list does not have.
    if (const char* at = std::getenv("NXRT_OWN_OFFLINE_CROWDS")) {
        using namespace games::ObeliskChamber::own_read;
        auto more = std::make_shared<own::Scene>(*now.world);
        own_texture_seen = [](uint64_t handle, uint64_t object) { g_objects[handle] = object; };
        char* end = nullptr;
        for (Addr a = std::strtoull(at, &end, 16); a; a = std::strtoull(end, &end, 16)) {
            Reader r;
            const bool read = own_crowd(r, a, *more);
            std::printf("crowd %llx: %s, %zu people\n", static_cast<unsigned long long>(a), read ? "read" : "could not be read", read ? more->crowds.back().people->size() : size_t{0});
        }
        own_texture_seen = nullptr;
        now.world = std::move(more);
    }
    if (const char* from = std::getenv("NXRT_OWN_OFFLINE_CAMERA")) {
        auto moved = std::make_shared<own::Scene>(*now.world);
        if (look_from(from, *moved)) {
            follow_camera(*moved, *scene->world);
            now.world = std::move(moved);
        }
        else std::fprintf(stderr, "NXRT_OWN_OFFLINE_CAMERA: six numbers, the camera's place and what it looks at\n");
        for (const own::Draw& d : scene->world->clear_draws) {
            const own::Instance& o = scene->world->instances[d.first_instance];
            float at[3];
            for (int k = 0; k < 3; ++k) {
                const float* row = o.world + 4 * k;
                at[k] = row[0] * d.bounds.center[0] + row[1] * d.bounds.center[1] + row[2] * d.bounds.center[2] + row[3];
            }
            for (const own::ClearLook& l : scene->world->clear_looks)
                if (l.material == o.material_index) std::printf("see-through kind %u at %.1f %.1f %.1f\n", static_cast<unsigned>(l.kind), at[0], at[1], at[2]);
        }
    }
    if (const auto* size = std::getenv("OWN_OFFLINE_SUN_EDGE")) {
        const long edge = std::strtol(size, nullptr, 10);
        if (edge >= 512 && edge <= 8192 && now.world->sun.count) {
            auto world = std::make_shared<own::Scene>(*now.world);
            for (auto& step : world->sun.texel) step = 1.0f / static_cast<float>(edge);
            now.world = std::move(world);
        }
    }
    if (std::getenv("OWN_OFFLINE_TWO_MAPS")) {
        auto world = std::make_shared<own::Scene>(*now.world);
        world->sun = {};
        now.world = std::move(world);
    }
    if (now.light) g_first_probe = now.light->irradiance;
    if (now.light) {                                          // said on both, so that no picture is judged without it
        const own::Surroundings& a = now.light->surroundings;
        std::vector<uint64_t> wanted = {now.light->irradiance, a.mirrored};
        for (uint32_t i = 0; i < a.count; ++i) wanted.insert(wanted.end(), {a.boxes[i].diffuse, a.boxes[i].mirrored});
        for (uint32_t i = 0; i < a.fixed_count; ++i) wanted.push_back(a.fixed[i].diffuse);
        std::sort(wanted.begin(), wanted.end());
        wanted.erase(std::unique(wanted.begin(), wanted.end()), wanted.end());
        std::erase(wanted, 0);
        const auto missing = std::count_if(wanted.begin(), wanted.end(), [](uint64_t handle) { return !probe(handle); });
        std::printf("light cubes: %zu of %zu, from %s\n", wanted.size() - missing, wanted.size(), cubes.empty() ? "nowhere" : cubes.c_str());
        if (missing) {
            std::printf("WARNING: light cubes are missing: the light of the place and its rooms is a stand-in. This picture proves nothing about colours, darkness or exposure\n");
            std::fprintf(stderr, "WARNING: %zu of %zu light cubes are missing, no measure for colours, darkness or exposure: %s\n", static_cast<size_t>(missing), wanted.size(), argv[1]);
        }
    }
    std::printf("ground spots: %zu\n", now.world->spots.size());
    if (std::getenv("OWN_OFFLINE_NO_SPOTS")) {
        auto world = std::make_shared<own::Scene>(*now.world);
        world->spots.clear();
        now.world = std::move(world);
    }
    if (now.light && std::getenv("OWN_OFFLINE_NO_LOCAL")) {
        auto light = std::make_shared<own::Light>(*now.light);
        light->local.clear();
        now.light = std::move(light);
    }
    if (std::getenv("OWN_OFFLINE_CAMERA_SHADOWS")) {    // compare both sets of casters at the exact same camera
        auto world = std::make_shared<own::Scene>(*now.world);
        world->shadow_draws.clear();
        now.world = std::move(world);
    }
    if (const char* lens = std::getenv("OWN_OFFLINE_LENS")) {   // "size distance front" in place of the snapshot's focus (own::Lens)
        auto effects = now.effects ? std::make_shared<own::Effects>(*now.effects) : std::make_shared<own::Effects>();
        int front = 0;
        if (std::sscanf(lens, "%f %f %d", &effects->lens.size, &effects->lens.distance, &front) < 2) effects->lens = {};
        effects->lens.front = front != 0;
        now.effects = std::move(effects);
    }
    if (const char* shutter = std::getenv("OWN_OFFLINE_SHUTTER")) {   // "seconds points frame" in place of the snapshot's (own::Shutter)
        auto effects = now.effects ? std::make_shared<own::Effects>(*now.effects) : std::make_shared<own::Effects>();
        own::Shutter s;
        if (std::sscanf(shutter, "%f %u %f", &s.open, &s.points, &s.frame) < 1) s = {};
        effects->shutter = s;
        now.effects = std::move(effects);
    }
    if (const char* pull = std::getenv("OWN_OFFLINE_STREAKS")) {   // "strength points x y" in place of the snapshot's (own::Streaks). One that is left out stays
        auto effects = now.effects ? std::make_shared<own::Effects>(*now.effects) : std::make_shared<own::Effects>();
        own::Streaks& s = effects->streaks;
        std::sscanf(pull, "%f %u %f %f", &s.strength, &s.points, &s.center[0], &s.center[1]);
        now.effects = std::move(effects);
    }
    if (const char* radius = std::getenv("OWN_OFFLINE_SOFTEN")) {   // the radius in place of the snapshot's (own::Soften), 1 behind menus
        auto effects = now.effects ? std::make_shared<own::Effects>(*now.effects) : std::make_shared<own::Effects>();
        effects->soften.radius = static_cast<float>(std::atof(radius));
        now.effects = std::move(effects);
    }
    if (const char* back = std::getenv("OWN_OFFLINE_TIME_BACK")) {   // the progress in place of the snapshot's (own::TimeBack), with the game's own colours
        auto effects = now.effects ? std::make_shared<own::Effects>(*now.effects) : std::make_shared<own::Effects>();
        own::TimeBack& t = effects->time_back;
        t.progress = static_cast<float>(std::atof(back));
        t.dark = {0.44799f, 0.18646f, 0.29682f};
        t.bright = {0.29347f, 0.15411f, 0.40645f};
        t.tint = {0.82554f, 0.55261f, 1.0f};
        now.effects = std::move(effects);
    }
    if (const char* sharp = std::getenv("OWN_OFFLINE_SHARPNESS")) {   // in place of the game's own (own::Effects::sharpness)
        auto effects = now.effects ? std::make_shared<own::Effects>(*now.effects) : std::make_shared<own::Effects>();
        effects->sharpness = static_cast<float>(std::atof(sharp));
        now.effects = std::move(effects);
    }
    // Which effect is it? "a-b", or one number: only these emitters, as the reader lists them, or with a minus before it all but these. They are listed too.
    if (const char* only = std::getenv("OWN_OFFLINE_EMITTERS"); only && now.effects && now.effects->particles) {
        const bool without = *only == '-';
        char* end = nullptr;
        const unsigned long from = std::strtoul(only + without, &end, 10), to = *end == '-' ? std::strtoul(end + 1, nullptr, 10) : from;
        auto effects = std::make_shared<own::Effects>(*now.effects);
        auto particles = std::make_shared<own::Particles>(*effects->particles);
        for (size_t i = 0; i < particles->emitters.size(); ++i) {
            own::ParticleEmitter& e = particles->emitters[i];
            const own::ParticleSet* set = e.set < particles->sets.size() ? &particles->sets[e.set] : nullptr;
            std::printf("emitter %zu: name %llx, kind %u, set %u%s, pass %d, %u particles, %u bands, at %.2f %.2f %.2f, color %.3f %.3f %.3f %.3f, fade %.3f near %.3f\n", i, static_cast<unsigned long long>(e.name), e.kind, e.set,
                        set ? "" : " (none)", static_cast<int>(e.pass), e.count, e.bands, e.axes[3], e.axes[7], e.axes[11], e.color[0][0], e.color[0][1], e.color[0][2], e.color[0][3], e.fade, e.fades_near);
            if ((i >= from && i <= to) == without) {
                e.count = e.bands = 0;
                e.move = own::kNoMove;             // those that we move ourselves are counted there
            }
        }
        effects->particles = std::move(particles);
        now.effects = std::move(effects);
    }
    if (const char* out = std::getenv("OWN_OFFLINE_LEAVE_OUT")) {
        if (now.effects && now.effects->particles && std::strstr(out, "projected")) {
            auto effects = std::make_shared<own::Effects>(*now.effects);
            auto particles = std::make_shared<own::Particles>(*effects->particles);
            particles->marks.clear();
            effects->particles = std::move(particles);
            now.effects = std::move(effects);
        }
        if (now.effects) {
            auto effects = std::make_shared<own::Effects>(*now.effects);
            const own::Fog& f = effects->fog;
            std::fprintf(stderr, "fog: %g to %g m, power %g, %zu colours, the lowest %g %g %g, curve of %zu, %g at 0 and %g next to it; low fog %d\n", f.start, f.end, f.power,
                         f.ramp.size(), f.ramp.empty() ? 0 : f.ramp.back()[0], f.ramp.empty() ? 0 : f.ramp.back()[1], f.ramp.empty() ? 0 : f.ramp.back()[2],
                         f.curve.size(), f.curve.empty() ? 0 : f.curve[0][0], f.curve.size() < 2 ? 0 : f.curve[1][0], effects->height_fog.on());
            if (std::strstr(out, "fog")) effects->fog = {}, effects->height_fog = {};
            if (std::strstr(out, "bloom")) effects->bloom.strength = 0;
            if (std::strstr(out, "particles")) effects->particles = nullptr;
            now.effects = std::move(effects);
        }
        auto world = std::make_shared<own::Scene>(*now.world);
        if (std::strstr(out, "shafts")) world->sheets.clear();
        if (std::strstr(out, "solid") && world->draws.size() > 1) world->draws.resize(1);   // without any there is no picture
        if (std::strstr(out, "clear")) world->clear_draws.clear();
        if (std::strstr(out, "corners")) world->surfaces.corners.strength = 0;
        if (std::strstr(out, "contact")) world->surfaces.contact.opacity = 0;
        if (std::strstr(out, "wind"))
            for (own::Material& m : world->materials) m.sway = own::Sway::None;
        for (own::Material& m : world->materials) {
            if (std::strstr(out, "through")) m.through = 0;
            if (std::strstr(out, "cut_out")) m.cut_out = false;
            if (std::strstr(out, "whole")) m.whole = 1, m.fades_near = 0;
            if (std::strstr(out, "mirrored")) m.reflectance = 0;
        }
        now.world = std::move(world);
        if (now.characters && std::strstr(out, "lamp_shadow")) {
            auto people = std::make_shared<own::Characters>(*now.characters);
            people->lamps.clear();
            people->lamp_shapes = 0;
            std::erase_if(people->meshes, [](const own::CharacterMesh& m) { return m.lamp_maps && !m.sun_maps; });
            for (auto& m : people->meshes) m.lamp_maps = 0;
            now.characters = std::move(people);
        }
        if (now.light && std::strstr(out, "lamp_shine")) {
            auto light = std::make_shared<own::Light>(*now.light);
            for (own::LocalLight& lamp : light->local) lamp.gains[3] = 0;
            now.light = std::move(light);
        }
        if (now.light && (std::strstr(out, "rooms") || std::strstr(out, "bend"))) {   // the whole place's light alone; or what rooms mirror not bent to their walls
            auto light = std::make_shared<own::Light>(*now.light);
            if (std::strstr(out, "rooms")) light->surroundings.count = 0;
            for (auto& b : light->surroundings.boxes) b.has_walls = false;
            now.light = std::move(light);
        }
        if (now.light && (std::strstr(out, "sun") || std::strstr(out, "lamps"))) {
            auto light = std::make_shared<own::Light>(*now.light);
            if (std::strstr(out, "sun")) std::fill_n(light->sun_color, 3, 0.0f);
            if (std::strstr(out, "lamps")) light->local.clear();
            now.light = std::move(light);
        }
    }
    if (const char* place = std::getenv("OWN_OFFLINE_PUSH")) {
        auto world = std::make_shared<own::Scene>(*now.world);
        own::PlantPushes& p = world->pushes;
        std::array<float, 4>& at = p.points[0];
        at[3] = 0.4f;
        if (std::sscanf(place, "%f %f %f", &at[0], &at[1], &at[2]) == 3) {
            p = {1, p.points, {std::floor(at[0]) - 13, std::floor(at[2]) - 13}, 0.15f, 1, 0.5f, 0.4f};
            now.world = std::move(world);
        }
    }
    const std::shared_ptr<const own::Scene> base = now.world;   // without what was left out, for the views that move too
    const char* tempo = std::getenv("OWN_OFFLINE_CLOCK");   // seconds a frame, for what the wind moves. The effects go on by the game's own step. Else the clock stands still
    const std::shared_ptr<const own::Effects> going = now.effects;
    const float clock = tempo ? static_cast<float>(std::atof(tempo)) : 0.0f;
    const char* const drift = std::getenv("OWN_OFFLINE_CUBES_DRIFT");
    const std::shared_ptr<const own::Light> still = now.light;
    for (int i = 0; ok && i < frames; ++i) {
        if (drift && still && still->cubes) {
            auto light = std::make_shared<own::Light>(*still);
            auto cubes = std::make_shared<own::LightCubes>(*still->cubes);
            cubes->sky *= std::strcmp(drift, "all") == 0 ? (i & 1 ? 0.8f : 1.0f) : 1.0f + 0.002f * static_cast<float>(i % 8);
            light->cubes = std::move(cubes);
            now.light = std::move(light);
        }
        if (turn) {
            auto moved = std::make_shared<own::Scene>(*base);
            const float progress = static_cast<float>(i) / (frames - 1);
            const float sn = std::sin(progress * 1.57079633f), cs = std::cos(progress * 1.57079633f);
            const auto* m = base->view_projection;
            auto* v = moved->view_projection;
            own::FrameUniforms u{};
            std::memcpy(u.clip, m, sizeof u.clip);
            const auto rays = own::view_rays(u);
            const auto eye = [&](int k) { return -m[3] * rays.right[k] - m[7] * rays.up[k] - m[15] * rays.middle[k]; };
            for (int j = 0; j < 16; j += 4) {
                v[j] = cs * m[j] + sn * m[j+2];
                v[j+2] = cs * m[j+2] - sn * m[j];
                v[j+3] = m[j+3] + (m[j] - v[j]) * eye(0) + (m[j+2] - v[j+2]) * eye(2) - v[j] * (10 * progress);
            }
            follow_camera(*moved, *base);
            if (i && !cold) take_turns(moved->sun, now.world->sun, i);
            if (i & 1) std::reverse(moved->draws.begin(), moved->draws.end());
            now.world = std::move(moved);
        } else if (step != 0) {
            auto moved = std::make_shared<own::Scene>(*base);
            float* m = moved->view_projection;
            const float* right = base->view_projection;   // the first row's direction
            const float far = step * static_cast<float>(i) / std::sqrt(right[0] * right[0] + right[1] * right[1] + right[2] * right[2]);
            for (int r = 0; r < 4; ++r) m[4 * r + 3] -= far * (m[4 * r] * right[0] + m[4 * r + 1] * right[1] + m[4 * r + 2] * right[2]);
            follow_camera(*moved, *base);
            if (i && !cold) take_turns(moved->sun, now.world->sun, i);
            now.world = std::move(moved);
        }
        if (i || cold) {                                      // the snapshot's camera has another one before it
            auto next = std::make_shared<own::Scene>(*now.world);
            next->has_previous = next->anew = false;
            next->cut = cold;
            next->time = scene->world->time + clock * static_cast<float>(i);
            now.world = std::move(next);
        }
        if (clock > 0 && going && going->particles) {         // eight steps, then again from the first: the snapshot has no more effects than were there
            auto effects = std::make_shared<own::Effects>(*going);
            auto particles = std::make_shared<own::Particles>(*effects->particles);
            for (own::ParticleEmitter& e : particles->emitters) e.time += e.step * static_cast<float>(i % 8);
            effects->particles = std::move(particles);
            now.effects = std::move(effects);
        }
        gfx::FrameInfo fi;
        if (!(ok = rend->begin_frame(&fi))) break;
        if (i + 1 == frames) rend->capture_next_frame(&px, &w, &h);
        t = std::chrono::steady_clock::now();
        const uint32_t q = 2 * static_cast<uint32_t>(i);
        vkCmdResetQueryPool(fi.cmd, times, q, 2);
        vkCmdWriteTimestamp2(fi.cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, times, q);
        const VkImageView v = own.record(fi.cmd, fi.slot, now, {width, height}, top_first, VK_NULL_HANDLE, resolve, texture, {}, smoothing);
        vkCmdWriteTimestamp2(fi.cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, times, q + 1);
        record_ms = ms_since(t);
        if (i >= frames / 2) record_times.push_back(record_ms);
        shadow_maps += own.stats().shadow_maps;
        shadow_draws += own.stats().shadow_draws;
        copies += own.stats().shadow_copies;
        world_triangles += own.stats().world_shadow_triangles;
        if (v) pass.record(fi.cmd, fi.view, fi.extent, v, {width, height}, nullptr, false);
        rend->end_frame();
        ok = v != VK_NULL_HANDLE;
    }
    const own::Scene& s = *scene->world;
    const own::Stats st = own.stats();
    std::printf("scenery: %u batches of materials with one layer, %u of common ones, by the programs of their own\n", st.one_layer_batches, st.common_batches);
    if (now.effects && now.effects->particles)
        std::printf("projected marks: %zu emitters, %u visible boxes\n", now.effects->particles->marks.size(), st.projected_marks);
    if (now.characters)
        std::printf("shadows from lamps: %zu lamps picked, %u of them in the picture with %u sides, %u reach everywhere, %u shapes of their own, %u drawn, %u batches of the scenery look\n",
                    now.characters->lamps.size(), st.lamps_with_shadows, st.lamp_sides, st.lamps_everywhere, now.characters->lamp_shapes, st.lamp_draws, st.lamp_batches);
    if (st.see_through)
        std::printf("water: %u see-through draws, %u of them bend the scene behind them, which is %s (%u pixels)\n", st.see_through, st.bent, !st.bent ? "not copied" : st.behind == own::Stats::Behind::Copied ? "copied around them" :
                    st.behind == own::Stats::Behind::Hidden ? "not copied, as none of them is seen" : st.behind == own::Stats::Behind::Whole ? "copied whole, as most of it was seen" : "copied, how much is not known", st.behind_pixels);
    if (const auto& view = s.sight)
        std::printf("hidden ground: %s, %zu of %zu cells covered, opacity %.3f, height %.2f to %.2f, cell %.2f, people %.2f\n",
                    st.hidden_ground ? "drawn" : "missing", static_cast<size_t>(std::count_if(view->covered.begin(), view->covered.end(),
                        [](uint8_t x) { return x != 0; })), view->covered.size(), view->opacity, view->low, view->high, view->cell, view->on_people);
    if (own::part_enabled("surfaces")) {
        const auto& a = s.surfaces.corners;
        const auto& contact = s.surfaces.contact;
        std::printf("corners: radius %.3f bias %.3f power %.3f strength %.3f direct %.3f tint %.3f, contact %u steps %.3f\n",
                    a.radius, a.bias, a.power, a.strength, a.direct, a.tint, contact.steps, contact.opacity);
        const auto& b = s.surfaces.baked;
        std::printf("overhead heights: %s, shift %.3f power %.3f minimum %.3f, body boxes %zu\n",
                    b.texture ? "present" : "absent", b.shift, b.power, b.minimum, s.capsules.size());
    }
    std::printf("sun geometry: %llu world triangles, %llu in last frame\n", static_cast<unsigned long long>(world_triangles),
                static_cast<unsigned long long>(st.world_shadow_triangles));
    std::printf("sun totals: %u copies, %u draws over %d frames\n", copies, shadow_draws, frames);
    std::printf("personal shadows: %u maps, %u draws in last frame\n", st.personal_maps, st.personal_draws);
    std::printf("sun list: %zu draws, last frame %u shadow draws, %u missing\n", s.shadow_draws.size(), st.shadow_draws, st.shadow_dropped);
    std::printf("shadow maps: %u updates in replay, %u in last frame\n", shadow_maps, st.shadow_maps);
    if (const auto& l = scene->light)
        std::printf("sun: %.3f %.3f %.3f, RGB %.2f %.2f %.2f, sky %.2f %.2f %.2f, ground %.2f %.2f %.2f, exposure %.6g\n",
                    l->sun_direction[0], l->sun_direction[1], l->sun_direction[2], l->sun_color[0], l->sun_color[1], l->sun_color[2],
                    l->sky_color[0], l->sky_color[1], l->sky_color[2], l->ground_color[0], l->ground_color[1], l->ground_color[2], l->exposure);
    if (const auto& l = scene->light)
        std::printf("probe %05x, scattered sunlight %.5f %.5f %.5f, distant %.5f %.5f %.5f, area %.3f\n",
                    static_cast<unsigned>(l->irradiance & 0xfffff), l->shadow_tint[0]*l->shadow_gain, l->shadow_tint[1]*l->shadow_gain, l->shadow_tint[2]*l->shadow_gain,
                    l->distant_tint[0]*l->distant_gain, l->distant_tint[1]*l->distant_gain, l->distant_tint[2]*l->distant_gain, l->shade_area);
    if (now.light) {
        const own::Surroundings& a = now.light->surroundings;
        std::printf("surroundings: %s, %u boxes, left over %u, whole place mirrored %05x\n", a.read ? "read" : "not read", a.count, a.left_over, static_cast<unsigned>(a.mirrored & 0xfffff));
        for (uint32_t i = 0; i < a.count; ++i) {
            const auto& b = a.boxes[i];
            std::printf("  box at %.1f %.1f %.1f, half %.1f %.1f %.1f, walls %d: %.1f %.1f %.1f to %.1f %.1f %.1f, cubes %05x %05x\n", b.center[0], b.center[1], b.center[2], b.half[0], b.half[1], b.half[2],
                        b.has_walls, b.walls[0][0], b.walls[0][1], b.walls[0][2], b.walls[1][0], b.walls[1][1], b.walls[1][2],
                        static_cast<unsigned>(b.diffuse & 0xfffff), static_cast<unsigned>(b.mirrored & 0xfffff));
        }
        unsigned kinds[4]{};
        for (const auto& l : now.light->local) ++kinds[static_cast<unsigned>(l.kind)-1];
        std::printf("local lights: %u point, %u spot, %u rectangle, %u box\n", kinds[0], kinds[1], kinds[2], kinds[3]);
    }
    std::printf("read: %u objects, %zu draws, %zu instances, %zu materials (%u drawn in part), unsupported %u, invalid %u, %.3f ms\n", s.objects, s.draws.size(), s.instances.size(),
                s.materials.size(), s.partly, s.unsupported, s.invalid, read_ms);
    std::printf("see-through: %zu draws, %zu looks, unsupported %u, %u drawn, clock %.3f s\n", s.clear_draws.size(), s.clear_looks.size(), s.clear_unsupported,
                st.see_through, s.time);
    if (const auto& p = scene->characters)
        std::printf("characters: %u rows, %zu meshes, %zu palettes, %zu materials, unsupported %u, invalid %u\n",
                    p->objects, p->meshes.size(), p->palettes.size(), p->materials.size(), p->unsupported, p->invalid);
    std::printf("record: %u draws, %u instances, %u vertex binds, dropped %u, %.3f ms (validation %s, anisotropy %.0f)\n", st.draws, st.instances, st.vertex_binds, st.dropped, record_ms,
                dd.validation ? "on" : "off", anisotropy);
    size_t in_wind[2] = {}, triangles[2] = {};               // of the camera's draws: those whose material can sway, and all
    for (const own::Draw& d : s.draws) {
        const uint32_t m = s.instances[d.first_instance].material_index;
        for (const int k : {0, 1}) {
            if (!k && (m >= s.materials.size() || s.materials[m].sway == own::Sway::None)) continue;
            in_wind[k] += d.instance_count;
            triangles[k] += size_t{d.instance_count} * d.geometry.index_count / 3;
        }
    }
    if (now.effects) std::printf("lens: far away %.4f of the largest blur, sharp at %.2f m, near side %d\n", now.effects->lens.size, now.effects->lens.distance, now.effects->lens.front);
    if (now.effects) std::printf("sharpening after the upscaler: %.2f\n", now.effects->sharpness);
    if (now.effects) std::printf("motion blur: open for %.5f s, %u points, a frame of %.1f ms\n", now.effects->shutter.open, now.effects->shutter.points, now.effects->shutter.frame * 1000);
    if (now.effects) std::printf("soft picture: radius %.2f, %u times\n", now.effects->soften.radius, now.effects->soften.repeats);
    if (now.effects) std::printf("streaks: strength %.2f, %u points, towards %.3f %.3f\n", now.effects->streaks.strength, now.effects->streaks.points, now.effects->streaks.center[0], now.effects->streaks.center[1]);
    std::printf("wind %.2f: %zu of %zu instances can sway, %zu of %zu thousand triangles; drawn once more for it %u, for having moved %u\n", s.wind[3], in_wind[0], in_wind[1],
                triangles[0] / 1000, triangles[1] / 1000, st.swaying, st.movers);
    if (!record_times.empty()) {
        std::ranges::sort(record_times);
        std::printf("recording: median %.3f ms, %.3f to %.3f over %zu frames\n", record_times[record_times.size() / 2], record_times.front(), record_times.back(), record_times.size());
    }
    std::printf("materials %u, textures %u (%u missing)\n", st.materials, st.textures, st.textures_missing);
    std::map<std::pair<uint32_t, uint32_t>, const own::Instance*> names;   // for the motion of what moves by itself
    size_t named = 0, shared = 0;
    for (const own::Instance& i : s.instances) {
        if (!i.mover) continue;
        ++named;
        const auto [it, added] = names.try_emplace({i.object, i.mover}, &i);
        shared += !added && std::memcmp(it->second->world, i.world, sizeof i.world) != 0;
    }
    std::printf("camera: jitter %.6f %.6f in clip space, %s%s\n", s.jitter[0], s.jitter[1], s.cut ? "a cut" : "no cut",
                s.anew ? ", a new view" : "");
    std::printf("names: %zu of %zu instances, %zu at another place than the first of their name\n", named, s.instances.size(), shared);
    dev->wait_idle();
    std::vector<uint64_t> ticks(2 * static_cast<size_t>(frames));
    if (ok && vkGetQueryPoolResults(dev->device(), times, 0, qi.queryCount, ticks.size() * 8, ticks.data(), 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
        std::vector<double> gpu;                              // the later half: pipelines, textures and shadow maps are ready
        for (size_t i = static_cast<size_t>(frames) / 2; i < static_cast<size_t>(frames); ++i)
            gpu.push_back(static_cast<double>(ticks[2 * i + 1] - ticks[2 * i]) * dev->timestamp_period_ns() * 1e-6);
        std::sort(gpu.begin(), gpu.end());
        std::printf("GPU: median %.3f ms, %.3f to %.3f over %zu frames, anisotropy %.0f\n", gpu[gpu.size() / 2], gpu.front(), gpu.back(), gpu.size(), anisotropy);
    }
    if (st.smoothed)
        std::printf("smoothed by %s, %s\n", render_status::backend_name(own.upscaler()), st.fresh ? "anew in the last frame" : "going on from earlier frames");
    if (times) vkDestroyQueryPool(dev->device(), times, nullptr);
    if (ok && !top_first && px.size() == size_t{w} * h * 4) {
        const size_t row = size_t{w} * 4;
        for (uint32_t y = 0; y < h / 2; ++y)
            std::swap_ranges(px.begin() + y * row, px.begin() + (y + 1) * row, px.begin() + (h - 1 - y) * row);
    }
    if (ok && !services::album_write_png(argv[2], px.data(), w, h, &err)) { std::fprintf(stderr, "%s: %s\n", argv[2], err.c_str()); ok = false; }
    if (now.light && now.light->cubes) {
        const auto& made = own.cubes().counts;
        std::printf("light cubes made in %d frames: %u rooms and %u skies, %u times all at once\n", frames, made.rooms, made.skies, made.at_once);
    }
    if (std::getenv("OWN_OFFLINE_CUBES") && now.light) {
        const own::Surroundings& a = now.light->surroundings;
        compare_cubes(own.cubes(), now.light->irradiance, "whole place, soft");
        compare_cubes(own.cubes(), a.mirrored, "whole place, mirrored");
        for (uint32_t i = 0; i < a.count + (a.fixed_read ? a.fixed_count : 0); ++i) {
            const own::Surroundings::Box& box = i < a.count ? a.boxes[i] : a.fixed[i - a.count];
            compare_cubes(own.cubes(), box.diffuse, "room, soft");
            compare_cubes(own.cubes(), box.mirrored, "room, mirrored");
        }
    }
    pass.shutdown();
    own.shutdown();
    for (auto& [number, image] : g_probes)
        if (image) dev->destroy_image(image);
    extras::Taau::shutdown();
    for (auto& [key, b] : g_buffers)
        if (b) dev->destroy_buffer(b);
    for (auto& [object, t] : g_textures) {
        if (t.view) vkDestroyImageView(dev->device(), t.view, nullptr);
        if (t.layers) vkDestroyImageView(dev->device(), t.layers, nullptr);
        if (t.image) dev->destroy_image(t.image);
    }
    own::drop(dev->device(), g_sampler);
    for (VkSampler& s : g_samplers) own::drop(dev->device(), s);
    rend.reset();
    const gfx::ValidationStats v = dev->validation_stats();
    std::printf("validation: %llu errors, %llu warnings%s%s\n", static_cast<unsigned long long>(v.errors), static_cast<unsigned long long>(v.warnings),
                v.first_error.empty() ? "" : ": ", v.first_error.c_str());
    return ok && !v.errors ? 0 : 1;
}
