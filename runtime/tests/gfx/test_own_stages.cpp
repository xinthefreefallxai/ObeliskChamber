// SPDX-License-Identifier: GPL-3.0-or-later
// The stages of our own renderer that lie on the finished scene (own::Stage, src/gfx/own/own_part.h): Cover, Figures, Marks and MarksLate, headless, with
// made-up parts. A stage that nobody wants costs nothing and changes nothing. The others come in their order, after the fog, and what Marks and
// MarksLate write into the depth is there for the stages after them. And own::Part::before_scene: a pass of a part's own with this frame's textures. Validation must report nothing for the whole group.
#include <algorithm>
#include <chrono>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "nvn_present_pass.h"
#include "nxrt/gfx.h"
#include "nxrt/own_scene.h"
#include "own/own_renderer.h"
#include "own/own_vk.h"
#include "one_pipeline_store.h"
#include "sdr_output.h"
#include "test_framework.h"
NXTEST_GROUP(gfx_own_stages)

using namespace nxrt;
using namespace nxrt::gfx;
using own::Stage;

namespace {
#include "own/shaders/spv/place.vert.inc"
// The depth of a pixel as its colour:
//   layout(set = 0, binding = 0) uniform sampler2D u_depth;
//   layout(location = 0) out vec4 o_color;
//   void main() { o_color = vec4(vec3(texelFetch(u_depth, ivec2(gl_FragCoord.xy), 0).r), 1.0); }
constexpr uint32_t kSeenFrag[] = {
    0x07230203, 0x00010600, 0x000d000b, 0x00000024, 0x00000000, 0x00020011, 0x00000001, 0x0006000b,
    0x00000001, 0x4c534c47, 0x6474732e, 0x3035342e, 0x00000000, 0x0003000e, 0x00000000, 0x00000001,
    0x0008000f, 0x00000004, 0x00000004, 0x6e69616d, 0x00000000, 0x00000009, 0x0000000d, 0x00000010,
    0x00030010, 0x00000004, 0x00000007, 0x00040047, 0x00000009, 0x0000001e, 0x00000000, 0x00040047,
    0x0000000d, 0x00000021, 0x00000000, 0x00040047, 0x0000000d, 0x00000022, 0x00000000, 0x00040047,
    0x00000010, 0x0000000b, 0x0000000f, 0x00020013, 0x00000002, 0x00030021, 0x00000003, 0x00000002,
    0x00030016, 0x00000006, 0x00000020, 0x00040017, 0x00000007, 0x00000006, 0x00000004, 0x00040020,
    0x00000008, 0x00000003, 0x00000007, 0x0004003b, 0x00000008, 0x00000009, 0x00000003, 0x00090019,
    0x0000000a, 0x00000006, 0x00000001, 0x00000000, 0x00000000, 0x00000000, 0x00000001, 0x00000000,
    0x0003001b, 0x0000000b, 0x0000000a, 0x00040020, 0x0000000c, 0x00000000, 0x0000000b, 0x0004003b,
    0x0000000c, 0x0000000d, 0x00000000, 0x00040020, 0x0000000f, 0x00000001, 0x00000007, 0x0004003b,
    0x0000000f, 0x00000010, 0x00000001, 0x00040017, 0x00000011, 0x00000006, 0x00000002, 0x00040015,
    0x00000014, 0x00000020, 0x00000001, 0x00040017, 0x00000015, 0x00000014, 0x00000002, 0x0004002b,
    0x00000014, 0x00000017, 0x00000000, 0x0004002b, 0x00000006, 0x0000001f, 0x3f800000, 0x00050036,
    0x00000002, 0x00000004, 0x00000000, 0x00000003, 0x000200f8, 0x00000005, 0x0004003d, 0x0000000b,
    0x0000000e, 0x0000000d, 0x0004003d, 0x00000007, 0x00000012, 0x00000010, 0x0007004f, 0x00000011,
    0x00000013, 0x00000012, 0x00000012, 0x00000000, 0x00000001, 0x0004006e, 0x00000015, 0x00000016,
    0x00000013, 0x00040064, 0x0000000a, 0x00000018, 0x0000000e, 0x0007005f, 0x00000007, 0x00000019,
    0x00000018, 0x00000016, 0x00000002, 0x00000017, 0x00050051, 0x00000006, 0x0000001c, 0x00000019,
    0x00000000, 0x00070050, 0x00000007, 0x00000023, 0x0000001c, 0x0000001c, 0x0000001c, 0x0000001f,
    0x0003003e, 0x00000009, 0x00000023, 0x000100fd, 0x00010038,
};
// One of the game's textures, by its number of this frame:
//   #extension GL_EXT_nonuniform_qualifier : require
//   layout(set = 1, binding = 0) uniform sampler2D textures[];
//   layout(push_constant) uniform Number { uint number; };
//   layout(location = 0) out vec4 o_color;
//   void main() { o_color = textureLod(textures[number], vec2(0.5), 0.0); }
constexpr uint32_t kEarlyFrag[] = {
    0x07230203, 0x00010600, 0x000d000b, 0x00000020, 0x00000000, 0x00020011, 0x00000001, 0x00020011,
    0x000014b6, 0x0006000b, 0x00000001, 0x4c534c47, 0x6474732e, 0x3035342e, 0x00000000, 0x0003000e,
    0x00000000, 0x00000001, 0x0008000f, 0x00000004, 0x00000004, 0x6e69616d, 0x00000000, 0x00000009,
    0x0000000e, 0x00000012, 0x00030010, 0x00000004, 0x00000007, 0x00040047, 0x00000009, 0x0000001e,
    0x00000000, 0x00040047, 0x0000000e, 0x00000021, 0x00000000, 0x00040047, 0x0000000e, 0x00000022,
    0x00000001, 0x00030047, 0x00000010, 0x00000002, 0x00050048, 0x00000010, 0x00000000, 0x00000023,
    0x00000000, 0x00020013, 0x00000002, 0x00030021, 0x00000003, 0x00000002, 0x00030016, 0x00000006,
    0x00000020, 0x00040017, 0x00000007, 0x00000006, 0x00000004, 0x00040020, 0x00000008, 0x00000003,
    0x00000007, 0x0004003b, 0x00000008, 0x00000009, 0x00000003, 0x00090019, 0x0000000a, 0x00000006,
    0x00000001, 0x00000000, 0x00000000, 0x00000000, 0x00000001, 0x00000000, 0x0003001b, 0x0000000b,
    0x0000000a, 0x0003001d, 0x0000000c, 0x0000000b, 0x00040020, 0x0000000d, 0x00000000, 0x0000000c,
    0x0004003b, 0x0000000d, 0x0000000e, 0x00000000, 0x00040015, 0x0000000f, 0x00000020, 0x00000000,
    0x0003001e, 0x00000010, 0x0000000f, 0x00040020, 0x00000011, 0x00000009, 0x00000010, 0x0004003b,
    0x00000011, 0x00000012, 0x00000009, 0x00040015, 0x00000013, 0x00000020, 0x00000001, 0x0004002b,
    0x00000013, 0x00000014, 0x00000000, 0x00040020, 0x00000015, 0x00000009, 0x0000000f, 0x00040020,
    0x00000018, 0x00000000, 0x0000000b, 0x00040017, 0x0000001b, 0x00000006, 0x00000002, 0x0004002b,
    0x00000006, 0x0000001c, 0x3f000000, 0x0005002c, 0x0000001b, 0x0000001d, 0x0000001c, 0x0000001c,
    0x0004002b, 0x00000006, 0x0000001e, 0x00000000, 0x00050036, 0x00000002, 0x00000004, 0x00000000,
    0x00000003, 0x000200f8, 0x00000005, 0x00050041, 0x00000015, 0x00000016, 0x00000012, 0x00000014,
    0x0004003d, 0x0000000f, 0x00000017, 0x00000016, 0x00050041, 0x00000018, 0x00000019, 0x0000000e,
    0x00000017, 0x0004003d, 0x0000000b, 0x0000001a, 0x00000019, 0x00070058, 0x00000007, 0x0000001f,
    0x0000001a, 0x0000001d, 0x00000002, 0x0000001e, 0x0003003e, 0x00000009, 0x0000001f, 0x000100fd,
    0x00010038,
};
// The same for a part's own table of volumes, as the characters have one for the colour ramps of costumes:
//   #extension GL_EXT_nonuniform_qualifier : require
//   layout(set = 3, binding = 2) uniform sampler3D ramps[];
//   layout(push_constant) uniform Number { uint number; };
//   layout(location = 0) out vec4 o_color;
//   void main() { o_color = textureLod(ramps[number], vec3(0.5), 0.0); }
constexpr uint32_t kRampFrag[] = {
    0x07230203, 0x00010600, 0x000d000b, 0x00000020, 0x00000000, 0x00020011, 0x00000001, 0x00020011,
    0x000014b6, 0x0006000b, 0x00000001, 0x4c534c47, 0x6474732e, 0x3035342e, 0x00000000, 0x0003000e,
    0x00000000, 0x00000001, 0x0008000f, 0x00000004, 0x00000004, 0x6e69616d, 0x00000000, 0x00000009,
    0x0000000e, 0x00000012, 0x00030010, 0x00000004, 0x00000007, 0x00040047, 0x00000009, 0x0000001e,
    0x00000000, 0x00040047, 0x0000000e, 0x00000021, 0x00000002, 0x00040047, 0x0000000e, 0x00000022,
    0x00000003, 0x00030047, 0x00000010, 0x00000002, 0x00050048, 0x00000010, 0x00000000, 0x00000023,
    0x00000000, 0x00020013, 0x00000002, 0x00030021, 0x00000003, 0x00000002, 0x00030016, 0x00000006,
    0x00000020, 0x00040017, 0x00000007, 0x00000006, 0x00000004, 0x00040020, 0x00000008, 0x00000003,
    0x00000007, 0x0004003b, 0x00000008, 0x00000009, 0x00000003, 0x00090019, 0x0000000a, 0x00000006,
    0x00000002, 0x00000000, 0x00000000, 0x00000000, 0x00000001, 0x00000000, 0x0003001b, 0x0000000b,
    0x0000000a, 0x0003001d, 0x0000000c, 0x0000000b, 0x00040020, 0x0000000d, 0x00000000, 0x0000000c,
    0x0004003b, 0x0000000d, 0x0000000e, 0x00000000, 0x00040015, 0x0000000f, 0x00000020, 0x00000000,
    0x0003001e, 0x00000010, 0x0000000f, 0x00040020, 0x00000011, 0x00000009, 0x00000010, 0x0004003b,
    0x00000011, 0x00000012, 0x00000009, 0x00040015, 0x00000013, 0x00000020, 0x00000001, 0x0004002b,
    0x00000013, 0x00000014, 0x00000000, 0x00040020, 0x00000015, 0x00000009, 0x0000000f, 0x00040020,
    0x00000018, 0x00000000, 0x0000000b, 0x00040017, 0x0000001b, 0x00000006, 0x00000003, 0x0004002b,
    0x00000006, 0x0000001c, 0x3f000000, 0x0006002c, 0x0000001b, 0x0000001d, 0x0000001c, 0x0000001c,
    0x0000001c, 0x0004002b, 0x00000006, 0x0000001e, 0x00000000, 0x00050036, 0x00000002, 0x00000004,
    0x00000000, 0x00000003, 0x000200f8, 0x00000005, 0x00050041, 0x00000015, 0x00000016, 0x00000012,
    0x00000014, 0x0004003d, 0x0000000f, 0x00000017, 0x00000016, 0x00050041, 0x00000018, 0x00000019,
    0x0000000e, 0x00000017, 0x0004003d, 0x0000000b, 0x0000001a, 0x00000019, 0x00070058, 0x00000007,
    0x0000001f, 0x0000001a, 0x0000001d, 0x00000002, 0x0000001e, 0x0003003e, 0x00000009, 0x0000001f,
    0x000100fd, 0x00010038,
};

constexpr uint32_t kW = 96, kH = 64;
constexpr uint64_t kBase = 0x5900000000ull;   // the made-up address of the test's geometry buffer
constexpr float kNear = 0.1f, kFar = 10;      // the wall is so far away: its depth is kNear / kFar

struct Vertex { float p[3], n[3]; };
struct Mesh {                                 // a unit square around 0 that faces the camera
    Vertex v[4] = {{{-0.5f, -0.5f, 0}, {0, 0, 1}}, {{0.5f, -0.5f, 0}, {0, 0, 1}}, {{-0.5f, 0.5f, 0}, {0, 0, 1}}, {{0.5f, 0.5f, 0}, {0, 0, 1}}};
    uint16_t list[6] = {0, 1, 2, 2, 1, 3};
};
Buffer g_mesh;
own::Range resolve(uint64_t address, uint64_t bytes, bool) {
    if (address < kBase || address - kBase + bytes > sizeof(Mesh)) return {};
    return {g_mesh.buffer, address - kBase, true};
}

// What is recorded in a frame, counted where the renderer calls Vulkan.
int g_passes = 0, g_barriers = 0, g_copies = 0;
bool g_depth_attached = false;                // to the pass that began last
float g_target = own::Exposure{}.target;       // of a measured exposure
std::array<float, 3> g_mist = {0, 0, 480};     // the fog's colour
bool g_soft = false;                           // with a soft glow
int g_told = 0;                               // stages drawn in a picture whose exposure was measured in it
int g_early = 0;                              // see-through things that were given such an exposure before it was measured
PFN_vkCmdBeginRendering g_begin = nullptr;
PFN_vkCmdPipelineBarrier2 g_barrier = nullptr;
PFN_vkCmdCopyImage g_copy = nullptr;
PFN_vkCreateImageView g_view = nullptr;
int g_no_depths = -1;                         // how many depth images could not be made. Below zero: they can
VKAPI_ATTR void VKAPI_CALL count_begin(VkCommandBuffer cb, const VkRenderingInfo* info) { ++g_passes; g_depth_attached = info->pDepthAttachment && info->pDepthAttachment->imageView; g_begin(cb, info); }
VKAPI_ATTR void VKAPI_CALL count_barrier(VkCommandBuffer cb, const VkDependencyInfo* info) { ++g_barriers; g_barrier(cb, info); }
VKAPI_ATTR void VKAPI_CALL count_copy(VkCommandBuffer cb, VkImage from, VkImageLayout from_layout, VkImage to, VkImageLayout to_layout, uint32_t n, const VkImageCopy* parts) {
    ++g_copies;
    g_copy(cb, from, from_layout, to, to_layout, n, parts);
}
VKAPI_ATTR VkResult VKAPI_CALL view_or_none(VkDevice dev, const VkImageViewCreateInfo* i, const VkAllocationCallbacks* a, VkImageView* out) {
    if (g_no_depths < 0 || !(i->subresourceRange.aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT)) return g_view(dev, i, a, out);
    ++g_no_depths;
    *out = VK_NULL_HANDLE;
    return VK_ERROR_OUT_OF_DEVICE_MEMORY;
}

using Color = std::array<float, 3>;
using Pixels = std::vector<uint8_t>;
// What a made-up part does in one stage, in the middle of the picture.
struct Step {
    Stage stage;
    // One colour, the depth that it is given, that of what is solid, or nothing. In Stage::Transparent a depth like water's, or none, like glass.
    enum What { Paint, Sees, Ground, Nothing, Water, Glass } what = Paint;
    Color color = {};
    float depth = -1;                         // written there. Below 0: not
};
constexpr VkRect2D kMiddle = {{kW / 4, kH / 4}, {kW / 2, kH / 2}};

struct Made : own::Part {
    std::string id;
    std::vector<Step> steps;
    std::vector<std::string>* log;
    VkDevice d = VK_NULL_HANDLE;
    VkSampler sampler = VK_NULL_HANDLE;
    VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkPipeline pipe[2] = {};                  // [1]: for a pass with a depth, which it neither tests nor writes. Not every card takes another one there
    own::SlotSets sets;

    Made(std::string i, std::vector<Step> s, std::vector<std::string>* l) : id(std::move(i)), steps(std::move(s)), log(l) {}
    const char* name() const override { return id.c_str(); }
    static constexpr uint32_t kStages = static_cast<uint32_t>(Stage::MarksOver) + 1;   // a set for each: one that is bound may not change any more
    bool init(const own::Shared& shared) override {
        d = shared.dev->device();
        const VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        sampler = own::make_sampler(d, si);
        set_layout = own::make_set_layout(d, {{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr}});
        if (!sampler || !set_layout || !sets.init(d, set_layout, {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1}}, own::kSlots * kStages)) return false;
        layout = own::make_pipeline_layout(d, {set_layout});
        own::PipelineDesc pd;
        pd.layout = layout;
        pd.vs = own::make_module(d, kPlaceVert, sizeof kPlaceVert);
        pd.fs = own::make_module(d, kSeenFrag, sizeof kSeenFrag);
        pd.color = own::kSceneFormat;
        for (VkPipeline& p : pipe) {
            p = layout && pd.vs && pd.fs ? own::make_pipeline(d, pd) : VK_NULL_HANDLE;
            pd.depth = own::kDepthFormat;
        }
        own::drop(d, pd.vs);
        own::drop(d, pd.fs);
        return pipe[0] && pipe[1];
    }
    void shutdown() override {
        for (VkPipeline& p : pipe) own::drop(d, p);
        own::drop(d, layout);
        sets.shutdown(d);
        own::drop(d, set_layout);
        own::drop(d, sampler);
    }
    virtual VkImageView seen(const own::Context& c) const { return c.depth; }   // what Sees shows
    bool has(Stage s) const { return std::any_of(steps.begin(), steps.end(), [s](const Step& i) { return i.stage == s; }); }
    bool wants(Stage s, const own::Context&) const override {
        CHECK(s == Stage::Mist || s == Stage::Pulse || s == Stage::Cover || s == Stage::Figures || s == Stage::Marks || s == Stage::FiguresLate || s == Stage::MarksLate ||
              s == Stage::ClothDepth || s == Stage::ClothLines);
        return has(s);
    }
    bool in_cloth(const own::Context&) const override { return has(Stage::ClothDepth) || has(Stage::Cloth) || has(Stage::ClothLines); }
    bool in_air_early(const own::Context&) const override { return has(Stage::AirEarly); }
    bool in_air(const own::Context&) const override { return has(Stage::Air); }
    bool in_swung(const own::Context&) const override { return has(Stage::Swung); }
    bool in_marks_over(const own::Context&) const override { return has(Stage::MarksOver); }
    bool wants_behind() const override { return std::any_of(steps.begin(), steps.end(), [](const Step& i) { return i.what == Step::Water || i.what == Step::Glass; }); }
    void draw(own::Context& c, Stage s) override {
        g_early += s == Stage::Transparent && c.exposure_later && c.exposure_buffer;
        if (s == Stage::Solid || s == Stage::People || s == Stage::SolidLit || s == Stage::Sky || ((s == Stage::Transparent || s == Stage::Cloth) && !has(s))) return;
        CHECK(has(s));                        // asked for nothing else
        CHECK((c.depth == VK_NULL_HANDLE) == (s == Stage::Marks || s == Stage::MarksLate || s == Stage::Transparent || s == Stage::ClothDepth));
        CHECK((c.ground_depth == VK_NULL_HANDLE) == (c.depth == VK_NULL_HANDLE || s == Stage::ClothLines));
        CHECK(!c.exposure_later || c.exposure_buffer == c.exposure_later);
        g_told += c.exposure_later != VK_NULL_HANDLE;
        for (const Step& i : steps) {
            if (i.stage != s) continue;
            log->push_back(id + std::to_string(static_cast<int>(s)));
            if (i.what == Step::Nothing || i.what == Step::Glass) continue;
            if (i.what == Step::Water) {
                VkClearAttachment a = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, {}};
                a.clearValue.depthStencil.depth = i.depth;
                const VkClearRect rect = {kMiddle, 0, 1};
                vkCmdClearAttachments(c.cb, 1, &a, 1, &rect);
                continue;
            }
            if (i.what != Step::Paint) {
                const VkImageView view = i.what == Step::Ground ? c.ground_depth : seen(c);
                const VkDescriptorImageInfo ii = {sampler, view, view == c.depth ? c.depth_layout : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
                VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets[c.slot * kStages + static_cast<uint32_t>(s)], 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &ii};
                vkUpdateDescriptorSets(d, 1, &w, 0, nullptr);
                vkCmdSetScissor(c.cb, 0, 1, &kMiddle);
                vkCmdBindPipeline(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe[g_depth_attached]);
                vkCmdBindDescriptorSets(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &w.dstSet, 0, nullptr);
                vkCmdDraw(c.cb, 3, 1, 0, 0);
                continue;
            }
            VkClearAttachment a[2] = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, {}}, {VK_IMAGE_ASPECT_DEPTH_BIT, 0, {}}};
            a[0].clearValue.color = {{i.color[0], i.color[1], i.color[2], 1}};
            a[1].clearValue.depthStencil.depth = i.depth;
            const VkClearRect rect = {kMiddle, 0, 1};
            vkCmdClearAttachments(c.cb, i.depth < 0 ? 1 : 2, a, 1, &rect);
        }
    }
};

// One picture.
struct Picture {
    Pixels px;
    int passes = 0, barriers = 0, copies = 0;
    std::vector<std::string> log;
    bool slow = false;                        // nearly a second passed between two frames: the exposure may have started anew
};
// Draws one of the game's textures into an image of its own before the scene, and shows that image in Stage::Cover.
constexpr uint64_t kHandle = 7;
own::Picture g_texture;                       // what the handle is in this frame
own::Picture texture(uint64_t handle) { return handle == kHandle ? g_texture : own::Picture{}; }
struct Early : Made {
    const own::Shared* shared = nullptr;
    VkPipelineLayout early_layout = VK_NULL_HANDLE;
    VkPipeline early = VK_NULL_HANDLE;
    Image image;
    uint32_t number = 0;

    Early(std::string i, std::vector<std::string>* l) : Made(std::move(i), {{Stage::Cover, Step::Sees}}, l) {}
    bool init(const own::Shared& s) override {
        shared = &s;
        const VkPushConstantRange push = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 4};
        early_layout = own::part_layout(s, VK_NULL_HANDLE, &push);
        own::PipelineDesc pd;
        pd.layout = early_layout;
        pd.vs = own::make_module(s.dev->device(), kPlaceVert, sizeof kPlaceVert);
        pd.fs = own::make_module(s.dev->device(), kEarlyFrag, sizeof kEarlyFrag);
        pd.color = own::kSceneFormat;
        early = early_layout && pd.vs && pd.fs ? own::make_pipeline(s.dev->device(), pd) : VK_NULL_HANDLE;
        own::drop(s.dev->device(), pd.vs);
        own::drop(s.dev->device(), pd.fs);
        ImageDesc id;
        id.format = own::kSceneFormat;
        id.width = kW;
        id.height = kH;
        id.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        id.name = "stages test image";
        return early && s.dev->create_image(id, &image) == VK_SUCCESS && Made::init(s);
    }
    void shutdown() override {
        if (image) shared->dev->destroy_image(image);
        image = {};
        own::drop(shared->dev->device(), early);
        own::drop(shared->dev->device(), early_layout);
        Made::shutdown();
    }
    void prepare(own::Context& c) override {
        log->push_back(id + " prepare");
        number = shared->textures->texture(c, kHandle);
    }
    own::ShadowCasters shadow_casters(const own::Context& c, const own::ShadowView& v) const override {   // asked by the light
        log->push_back(id + " light");
        return Made::shadow_casters(c, v);
    }
    void before_scene(own::Context& c) override {
        log->push_back(id + " before");
        CHECK(number != 0);
        CHECK(c.depth == VK_NULL_HANDLE);
        own::image_barrier(c.cb, image.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                           VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        VkRenderingAttachmentInfo a = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        a.imageView = image.view;
        a.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        a.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea.extent = c.extent;
        ri.layerCount = 1;
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &a;
        const VkDescriptorSet both[2] = {c.frame_set, shared->textures->set(c)};
        const VkRect2D all = {{0, 0}, c.extent};
        vkCmdBeginRendering(c.cb, &ri);
        vkCmdSetViewport(c.cb, 0, 1, &c.viewport);
        vkCmdSetScissor(c.cb, 0, 1, &all);
        vkCmdBindPipeline(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, early);
        vkCmdBindDescriptorSets(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, early_layout, 0, 2, both, 0, nullptr);
        vkCmdPushConstants(c.cb, early_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 4, &number);
        vkCmdDraw(c.cb, 3, 1, 0, 0);
        vkCmdEndRendering(c.cb);
        own::image_barrier(c.cb, image.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                           VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                           VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    }
    VkImageView seen(const own::Context&) const override { return image.view; }
};

// A clock of its own: the exposure starts anew after a second without a picture, and a busy PC can take that long for one.
std::chrono::steady_clock::time_point g_now;
std::chrono::steady_clock::time_point next_frame() { return g_now += std::chrono::milliseconds(16); }

struct Rig {
    gfxtest::SdrOutput sdr;
    std::unique_ptr<Device> dev;
    std::unique_ptr<Renderer> rend;
    nvn::be::PresentPass pass;
    own::Renderer own{next_frame};

    bool make() {
        DeviceDesc dd;
        dd.validation = dd.headless = 1;
        std::string err;
        dev = Device::create(dd, &err);
        if (!dev) { std::printf("    device: %s\n", err.c_str()); return false; }
        CHECK(dev->validation_enabled());
        RendererDesc rd;
        rd.headless_width = kW;
        rd.headless_height = kH;
        rend = Renderer::create(*dev, rd, &err);
        if (!rend || !pass.init(*dev, rend->format()) || !own.init(*dev)) return false;
        const Mesh m;
        if (dev->create_buffer(sizeof m, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT, MemoryUse::Upload, &g_mesh, "stages test mesh") != VK_SUCCESS)
            return false;
        std::memcpy(g_mesh.mapped, &m, sizeof m);
        dev->flush_buffer(g_mesh);
        g_begin = std::exchange(vkCmdBeginRendering, count_begin);
        g_barrier = std::exchange(vkCmdPipelineBarrier2, count_barrier);
        g_copy = std::exchange(vkCmdCopyImage, count_copy);
        return true;
    }
    ~Rig() {
        if (g_begin) vkCmdBeginRendering = std::exchange(g_begin, nullptr);
        if (g_barrier) vkCmdPipelineBarrier2 = std::exchange(g_barrier, nullptr);
        if (g_copy) vkCmdCopyImage = std::exchange(g_copy, nullptr);
        if (g_view) vkCreateImageView = std::exchange(g_view, nullptr);
        g_no_depths = -1;
        if (!dev) return;
        dev->wait_idle();
        pass.shutdown();
        own.shutdown();
        if (g_mesh) dev->destroy_buffer(g_mesh);
        g_mesh = {};
        rend.reset();
        const ValidationStats v = dev->validation_stats();
        if (!v.first_error.empty()) std::printf("      first error: %s\n", v.first_error.c_str());
        CHECK_EQ(v.errors, 0ull);
        CHECK_EQ(v.warnings, 0ull);
        CHECK_EQ(dev->memory_stats().allocations, 0ull);
    }
};

own::FrameScene wall(bool fog, bool measured = false, bool contrast = false) {
    auto s = std::make_shared<own::Scene>();
    s->width = kW;
    s->height = kH;
    const float m[16] = {2.0f * kH / kW, 0, 0, 0, 0, 2, 0, 0, 0, 0, 0, kNear, 0, 0, -1, 0};
    std::memcpy(s->view_projection, m, sizeof m);
    const auto attr = [](uint32_t offset) { return own::Attribute{kBase + offset, sizeof(Vertex) * 4 - offset, sizeof(Vertex), VK_FORMAT_R32G32B32_SFLOAT}; };
    own::Geometry g;
    g.index_address = kBase + offsetof(Mesh, list);
    g.index_count = 6;
    g.position = attr(offsetof(Vertex, p));
    g.normal = attr(offsetof(Vertex, n));
    own::Instance i;
    i.world[0] = i.world[5] = 40;
    i.world[10] = 1;
    i.world[11] = -kFar;
    s->draws.push_back({g, 0, 1});
    s->instances.push_back(i);
    auto e = std::make_shared<own::Effects>();
    e->exposure.automatic = measured;
    if (contrast) e->exposure.bright_contrast = 0.5f;
    e->exposure.target = g_target;
    e->soft_glow.amount = g_soft ? 1.0f : 0.0f;
    e->bloom.strength = 0;
    if (fog) {
        e->fog.ramp = {g_mist, g_mist};
        e->fog.start = 1;
        e->fog.end = kFar;
    }
    own::FrameScene f;
    f.world = std::move(s);
    f.effects = std::move(e);
    return f;
}

// A wall that fills the picture, with these parts on it. calls: 0 through Renderer::record, 1 through scene and finish, 2 with what is in the air held back until
// others have drawn, 3 the same, but nobody asks for it before finish.
bool picture(Picture& out, std::vector<std::pair<std::string, std::vector<Step>>> parts, bool fog = false, int calls = 0, bool measured = false, bool contrast = false) {
    std::vector<std::string> log;             // outlives the rig, whose parts write to it
    Rig r;
    for (auto& [id, steps] : parts) r.own.add(std::make_unique<Made>(id, std::move(steps), &log));
    if (!r.make()) return false;
    const own::FrameScene scene = wall(fog, measured, contrast);
    auto before = std::chrono::steady_clock::now();
    for (int i = 0; i < 3; ++i) {
        FrameInfo fi;
        if (!r.rend->begin_frame(&fi)) return false;
        uint32_t w = 0, h = 0;
        const auto now = std::chrono::steady_clock::now();
        out.slow = out.slow || (i && now - before > std::chrono::milliseconds(700));
        before = now;
        if (i == 2) r.rend->capture_next_frame(&out.px, &w, &h);
        log.clear();
        g_passes = g_barriers = g_copies = 0;
        VkImageView v = VK_NULL_HANDLE;
        if (!calls) {
            v = r.own.record(fi.cmd, fi.slot, scene, {kW, kH}, true, VK_NULL_HANDLE, resolve);
        } else if (r.own.scene(fi.cmd, fi.slot, scene, {kW, kH}, true, VK_NULL_HANDLE, resolve, nullptr, {}, calls > 1)) {
            if (calls > 1) log.push_back("others");
            if (calls == 2) r.own.air(fi.cmd);
            if (calls > 1) log.push_back("finish");
            v = r.own.finish(fi.cmd);
        }
        out.passes = g_passes;
        out.barriers = g_barriers;
        out.copies = g_copies;
        if (v) r.pass.record(fi.cmd, fi.view, fi.extent, v, {kW, kH}, nullptr, false);
        r.rend->end_frame();
        if (!v) return false;
    }
    out.log = log;
    return out.px.size() == size_t{kW} * kH * 4;
}
std::array<int, 3> at(const Picture& p, uint32_t x, uint32_t y) {
    const uint8_t* c = &p.px[(size_t{y} * kW + x) * 4];
    return {c[0], c[1], c[2]};
}
std::array<int, 3> middle(const Picture& p) { return at(p, kW / 2, kH / 2); }
bool near(const std::array<int, 3>& a, const std::array<int, 3>& b) { return std::abs(a[0] - b[0]) <= 1 && std::abs(a[1] - b[1]) <= 1 && std::abs(a[2] - b[2]) <= 1; }
constexpr Color kRed = {1, 0, 0}, kGreen = {0, 1, 0}, kBlue = {0, 0, 1}, kYellow = {1, 1, 0}, kPink = {1, 0, 1}, kCyan = {0, 1, 1}, kBlack = {0, 0, 0}, kWhite = {1, 1, 1};
}  // namespace

// Reads the texture with the number 0, as a shader does that forgets to look whether there is one.
struct Forgets : Early {
    using Early::Early;
    void prepare(own::Context&) override {}
    void before_scene(own::Context&) override {}
    void draw(own::Context& c, Stage s) override {
        if (s != Stage::Cover) return;
        const VkDescriptorSet both[2] = {c.frame_set, shared->textures->set(c)};
        vkCmdSetScissor(c.cb, 0, 1, &kMiddle);
        vkCmdBindPipeline(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, early);
        vkCmdBindDescriptorSets(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, early_layout, 0, 2, both, 0, nullptr);
        vkCmdPushConstants(c.cb, early_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 4, &number);
        vkCmdDraw(c.cb, 3, 1, 0, 0);
    }
};

// The texture behind the handle is another one in every frame, so the picture is right only when this frame's was there to read.
NXTEST(a_pass_before_the_scene) {
    constexpr float kGrey[] = {0.1f, 0.3f, 0.5f, 0.2f, 0.7f};
    constexpr int kFrames = 5;
    std::vector<std::string> log;
    Picture got, same;
    REQUIRE(picture(same, {{"a", {{Stage::Cover, Step::Paint, {kGrey[4], kGrey[4], kGrey[4]}}}}}));
    {
        Rig r;
        r.own.add(std::make_unique<Early>("a", &log));
        r.own.add(std::make_unique<Early>("b", &log));
        REQUIRE(r.make());
        std::array<Image, kFrames> images;
        const VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        VkSampler sampler = own::make_sampler(r.dev->device(), si);
        for (int i = 0; i < kFrames; ++i) {
            ImageDesc id;
            id.format = own::kSceneFormat;
            id.name = "stages test texture";
            REQUIRE(r.dev->create_image(id, &images[i]) == VK_SUCCESS);
            REQUIRE(r.dev->submit_once([&](VkCommandBuffer cb) {
                own::image_barrier(cb, images[i].image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, 0,
                                   VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
                const VkClearColorValue grey = {{kGrey[i], kGrey[i], kGrey[i], 1}};
                const VkImageSubresourceRange whole = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                vkCmdClearColorImage(cb, images[i].image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &grey, 1, &whole);
                own::image_barrier(cb, images[i].image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                   VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                                   VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            }));
        }
        own::FrameScene scene = wall(false);
        scene.light = std::make_shared<own::Light>();   // only a sun that was read asks for what casts shadows
        for (int i = 0; i < kFrames; ++i) {
            FrameInfo fi;
            REQUIRE(r.rend->begin_frame(&fi));
            uint32_t w = 0, h = 0;
            if (i == kFrames - 1) r.rend->capture_next_frame(&got.px, &w, &h);
            log.clear();
            g_texture = {images[i].view, sampler, static_cast<uint64_t>(i) + 1};
            const VkImageView v = r.own.record(fi.cmd, fi.slot, scene, {kW, kH}, true, VK_NULL_HANDLE, resolve, texture);
            CHECK(v != VK_NULL_HANDLE);
            if (v) r.pass.record(fi.cmd, fi.view, fi.extent, v, {kW, kH}, nullptr, false);
            r.rend->end_frame();
            const std::vector<std::string> first = {"a prepare", "b prepare", "a before", "b before"};
            REQUIRE(log.size() > first.size());
            CHECK(std::equal(first.begin(), first.end(), log.begin()));
            CHECK(log[first.size()] == "a light");
            CHECK_EQ(static_cast<int>(std::count(log.begin(), log.end(), "a before")), 1);
            CHECK_EQ(static_cast<int>(std::count(log.begin(), log.end(), "b before")), 1);
        }
        r.dev->wait_idle();
        own::drop(r.dev->device(), sampler);
        for (Image& i : images) r.dev->destroy_image(i);
        g_texture = {};
    }
    REQUIRE(got.px.size() == size_t{kW} * kH * 4);
    CHECK(near(middle(got), middle(same)));
}

// A part that forgets it for a volume. Its table is made as the characters make theirs, where only place 0 is written before a costume comes.
struct ForgetsVolume : Forgets {
    VkDescriptorSetLayout table = VK_NULL_HANDLE;
    own::SlotSets sets;

    using Forgets::Forgets;
    bool init(const own::Shared& s) override {
        if (!Forgets::init(s)) return false;
        VkDevice d = s.dev->device();
        own::drop(d, early);
        own::drop(d, early_layout);
        const VkDescriptorBindingFlags some = VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT;
        const VkDescriptorSetLayoutBindingFlagsCreateInfo fi = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO, nullptr, 1, &some};
        table = own::make_set_layout(d, {{2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 17, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr}}, &fi);
        if (!table || !sets.init(d, table, {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 17}}, own::kSlots)) return false;
        const VkDescriptorImageInfo nothing = s.textures->gap(true);
        for (uint32_t i = 0; i < own::kSlots; ++i) {
            const VkWriteDescriptorSet w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, sets[i], 2, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &nothing};
            vkUpdateDescriptorSets(d, 1, &w, 0, nullptr);
        }
        const VkPushConstantRange push = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 4};
        early_layout = own::part_layout(s, table, &push);
        own::PipelineDesc pd;
        pd.layout = early_layout;
        pd.vs = own::make_module(d, kPlaceVert, sizeof kPlaceVert);
        pd.fs = own::make_module(d, kRampFrag, sizeof kRampFrag);
        pd.color = own::kSceneFormat;
        early = early_layout && pd.vs && pd.fs ? own::make_pipeline(d, pd) : VK_NULL_HANDLE;
        own::drop(d, pd.vs);
        own::drop(d, pd.fs);
        return early != VK_NULL_HANDLE;
    }
    void shutdown() override {
        sets.shutdown(shared->dev->device());
        own::drop(shared->dev->device(), table);
        Forgets::shutdown();
    }
    void draw(own::Context& c, Stage s) override {
        const VkDescriptorSet mine = sets[c.slot];
        if (s == Stage::Cover) vkCmdBindDescriptorSets(c.cb, VK_PIPELINE_BIND_POINT_GRAPHICS, early_layout, 3, 1, &mine, 0, nullptr);
        Forgets::draw(c, s);
    }
};
// Place 0 of the table is there in every slot, also when everything was made anew: white for players, magenta here. The table of volumes too.
NXTEST(a_forgotten_question) {
    const char* was = std::getenv("NXRT_GFX_OWN_LOUD_GAPS");
    const std::string before = was ? was : "";
    std::vector<std::string> log;
    const auto forgets = [&](bool volume) -> std::unique_ptr<own::Part> {
        if (volume) return std::make_unique<ForgetsVolume>("a", &log);
        return std::make_unique<Forgets>("a", &log);
    };
    for (const auto& [loud, volume] : {std::pair{true, false}, std::pair{false, false}, std::pair{true, true}, std::pair{false, true}}) {
        _putenv_s("NXRT_GFX_OWN_LOUD_GAPS", loud ? "1" : "0");
        Picture same;
        REQUIRE(picture(same, {{"a", {{Stage::Cover, Step::Paint, loud ? kPink : Color{1, 1, 1}}}}}));
        Rig r;
        r.own.add(forgets(volume));
        REQUIRE(r.make());
        const own::FrameScene scene = wall(false);
        for (int i = 0; i < 2 * static_cast<int>(own::kSlots); ++i) {
            if (i == static_cast<int>(own::kSlots)) {
                r.dev->wait_idle();
                r.own.shutdown();
                r.own.add(forgets(volume));
                REQUIRE(r.own.init(*r.dev));
            }
            Picture got;
            FrameInfo fi;
            REQUIRE(r.rend->begin_frame(&fi));
            uint32_t w = 0, h = 0;
            r.rend->capture_next_frame(&got.px, &w, &h);
            const VkImageView v = r.own.record(fi.cmd, static_cast<uint32_t>(i), scene, {kW, kH}, true, VK_NULL_HANDLE, resolve);
            CHECK(v != VK_NULL_HANDLE);
            if (v) r.pass.record(fi.cmd, fi.view, fi.extent, v, {kW, kH}, nullptr, false);
            r.rend->end_frame();
            REQUIRE(got.px.size() == size_t{kW} * kH * 4);
            CHECK(near(middle(got), middle(same)));
        }
    }
    _putenv_s("NXRT_GFX_OWN_LOUD_GAPS", before.c_str());
}

NXTEST(stages_nobody_wants) {
    for (const bool two : {false, true}) {
        for (const bool fog : {false, true}) {
            Picture without, with;
            REQUIRE(picture(without, {}, fog, two));
            REQUIRE(picture(with, {{"idle", {}}, {"idle too", {}}}, fog, two));
            CHECK(with.px == without.px);
            CHECK_EQ(with.passes, without.passes);
            CHECK_EQ(with.barriers, without.barriers);
            CHECK(with.log.empty());
        }
    }
}

// A part is drawn only in those of the scene's own stages that it says it draws in, and in all of them if it says nothing.
NXTEST(stages_of_the_scene) {
    struct Told : own::Part {
        std::vector<Stage> only;
        std::vector<Stage>* seen;
        Told(std::vector<Stage> o, std::vector<Stage>* s) : only(std::move(o)), seen(s) {}
        const char* name() const override { return "told"; }
        bool init(const own::Shared&) override { return true; }
        void shutdown() override {}
        bool in_scene(Stage s) const override { return only.empty() ? Part::in_scene(s) : std::find(only.begin(), only.end(), s) != only.end(); }
        void draw(own::Context&, Stage s) override { seen->push_back(s); }
    };
    const std::vector<Stage> all = {Stage::Solid, Stage::People, Stage::SolidLit, Stage::Sky, Stage::Transparent};
    std::vector<Stage> seen[4];
    const std::vector<Stage> told[4] = {{}, {Stage::Sky}, {Stage::Solid, Stage::Transparent}, {Stage::Overlay}};
    Rig r;
    for (int i = 0; i < 4; ++i) r.own.add(std::make_unique<Told>(told[i], &seen[i]));
    REQUIRE(r.make());
    const own::FrameScene scene = wall(false);
    FrameInfo fi;
    REQUIRE(r.rend->begin_frame(&fi));
    CHECK(r.own.record(fi.cmd, 0, scene, {kW, kH}, true, VK_NULL_HANDLE, resolve) != VK_NULL_HANDLE);
    r.rend->end_frame();
    CHECK(seen[0] == all);
    CHECK(seen[1] == told[1]);
    CHECK(seen[2] == told[2]);
    CHECK(seen[3].empty());
}

// Each stage paints over the ones before it. The part that is added first has the later stage of a pair, so the order of the parts does not decide it.
NXTEST(stages_in_their_order) {
    const std::vector<Step> all = {{Stage::Mist, Step::Paint, kCyan}, {Stage::Cloth, Step::Paint, kGreen}, {Stage::ClothLines, Step::Paint, kYellow}, {Stage::AirEarly, Step::Paint, kBlack}, {Stage::Pulse, Step::Paint, kPink}, {Stage::Cover, Step::Paint, kRed}, {Stage::Figures, Step::Paint, kGreen}, {Stage::Marks, Step::Paint, kBlue}, {Stage::FiguresLate, Step::Paint, kWhite},
                                   {Stage::Swung, Step::Paint, kCyan}, {Stage::Air, Step::Paint, kYellow}, {Stage::MarksLate, Step::Paint, kPink}};
    const auto name = [](const char* id, Stage s) { return id + std::to_string(static_cast<int>(s)); };
    Picture plain;
    REQUIRE(picture(plain, {}));
    for (size_t n = 1; n <= all.size(); ++n) {
        Picture alone, both, two;
        REQUIRE(picture(alone, {{"a", {all[n - 1]}}}));
        CHECK(!near(middle(alone), middle(plain)));
        CHECK(at(alone, 2, 2) == at(plain, 2, 2));
        std::vector<Step> odd, even;
        std::vector<std::string> order;
        for (size_t i = 0; i < n; ++i) {
            (i % 2 ? odd : even).push_back(all[i]);
            order.push_back(name(i % 2 ? "a" : "b", all[i].stage));
        }
        REQUIRE(picture(both, {{"a", odd}, {"b", even}}));
        CHECK(both.log == order);
        CHECK(both.px == alone.px);
        CHECK_EQ(both.passes - plain.passes, static_cast<int>(n < 6 ? n : n < 7 ? n - 1 : n - 2));   // Pulse, Cover and Figures share one
        REQUIRE(picture(two, {{"a", odd}, {"b", even}}, false, 1));
        CHECK(two.log == order);
        CHECK(near(middle(two), middle(alone)));
        // What others draw lies over the first eight and under the late outlines, the air and the last marks.
        const auto under = static_cast<ptrdiff_t>(std::min<size_t>(n, 8));
        for (const int calls : {2, 3}) {
            Picture held;
            REQUIRE(picture(held, {{"a", odd}, {"b", even}}, false, calls));
            std::vector<std::string> expected(order.begin(), order.begin() + under);
            expected.push_back("others");
            if (calls == 3) expected.push_back("finish");
            expected.insert(expected.end(), order.begin() + under, order.end());
            if (calls == 2) expected.push_back("finish");
            CHECK(held.log == expected);
            CHECK(near(middle(held), middle(alone)));
        }
        Picture only;                          // nothing else is there that would bring it in time
        REQUIRE(picture(only, {{"a", {all[n - 1]}}}, false, 2));
        const std::string its = name("a", all[n - 1].stage);
        CHECK(only.log == (n <= 8 ? std::vector<std::string>{its, "others", "finish"} : std::vector<std::string>{"others", its, "finish"}));
    }
    Picture one;                              // without cloth and anything early the four share a pass
    REQUIRE(picture(one, {{"a", {all[0], all[4], all[5], all[6]}}}));
    CHECK_EQ(one.passes - plain.passes, 1);
}

NXTEST(stages_after_the_fog) {
    Picture fog, clear;
    REQUIRE(picture(fog, {}, true));
    REQUIRE(picture(clear, {}));
    CHECK(!near(middle(fog), middle(clear)));
    for (const Stage s : {Stage::Cloth, Stage::ClothLines, Stage::AirEarly, Stage::Cover, Stage::Figures, Stage::Marks, Stage::FiguresLate, Stage::Swung, Stage::MarksLate}) {
        Picture in_fog, in_clear;
        REQUIRE(picture(in_fog, {{"a", {{s, Step::Paint, kGreen}}}}, true));
        REQUIRE(picture(in_clear, {{"a", {{s, Step::Paint, kGreen}}}}));
        CHECK(near(middle(in_fog), middle(in_clear)));
        CHECK(near(at(in_fog, 2, 2), at(fog, 2, 2)));
    }
}

// The first picture of a place has its exposure measured before anything is drawn on it that goes by the exposure.
NXTEST(stages_know_the_exposure) {
    for (const Stage s : {Stage::Mist, Stage::ClothDepth, Stage::Cloth, Stage::ClothLines, Stage::AirEarly, Stage::Cover, Stage::Figures, Stage::Marks, Stage::FiguresLate, Stage::Swung, Stage::Air, Stage::MarksLate, Stage::MarksOver}) {
        for (const int calls : {0, 2}) {
            Picture p;
            for (int tries = 0; tries < 10; ++tries) {
                p = {};
                g_told = g_early = 0;
                REQUIRE(picture(p, {{"a", {{s, Step::Paint, kGreen}}}}, false, calls, true));
                if (!p.slow) break;          // the PC has much else to do
            }
            if (p.slow) continue;
            CHECK_EQ(g_told, 1);              // the later ones have the last picture's
            CHECK_EQ(g_early, 0);
        }
    }
}

// Bright fog does not count in the exposure, which is measured before it is laid on: what is drawn after it is as bright as without fog.
NXTEST(stages_measure_before_the_fog) {
    for (const Stage s : {Stage::Cover, Stage::Air})
        for (const int calls : {0, 2}) {
            Picture in_fog, in_clear;
            REQUIRE(picture(in_fog, {{"a", {{s, Step::Paint, {0, 0.3f, 0}}}}}, true, calls, true));
            REQUIRE(picture(in_clear, {{"a", {{s, Step::Paint, {0, 0.3f, 0}}}}}, false, calls, true));
            CHECK(near(middle(in_fog), middle(in_clear)));
            CHECK(middle(in_clear)[1] > 40 && middle(in_clear)[1] < 230);
            CHECK(!near(at(in_fog, 2, 2), at(in_clear, 2, 2)));
        }
}

// The local contrast presses the wall and leaves all that is drawn on it later as it is, with fog and without.
NXTEST(stages_after_the_local_contrast) {
    g_target = 0.18f * 16;                    // the wall is four stops above the middle
    g_mist = {120, 120, 120};                 // bright enough to be pressed as well
    for (const bool fog : {false, true})
        for (const Stage s : {Stage::Mist, Stage::Cloth, Stage::AirEarly, Stage::Cover, Stage::Figures, Stage::Marks, Stage::FiguresLate, Stage::Air, Stage::MarksLate, Stage::MarksOver}) {
            Picture pressed, plain;
            const std::vector<std::pair<std::string, std::vector<Step>>> part = {{"a", {{s, Step::Paint, {0, 0.05f, 0}}}}};
            REQUIRE(picture(pressed, part, fog, 0, true, true));
            REQUIRE(picture(plain, part, fog, 0, true, false));
            CHECK(near(middle(pressed), middle(plain)));
            CHECK(middle(plain)[1] > 20 && middle(plain)[1] < 235);
            const auto a = at(pressed, 2, 2), b = at(plain, 2, 2);
            CHECK(a[0] + a[1] + a[2] + 30 < b[0] + b[1] + b[2]);
        }
    g_target = own::Exposure{}.target;
    g_mist = {0, 0, 480};
}

// The soft glow is that of the scene with mist, cloth, early effects and cover. What comes later lies over it and has none.
NXTEST(stages_and_the_soft_glow) {
    for (const bool fog : {false, true})
        for (const Stage s : {Stage::Mist, Stage::Cloth, Stage::AirEarly, Stage::Cover, Stage::Figures, Stage::Marks, Stage::FiguresLate, Stage::Air, Stage::MarksLate, Stage::MarksOver}) {
            Picture soft, plain;
            const std::vector<std::pair<std::string, std::vector<Step>>> part = {{"a", {{s, Step::Paint, {0, 0.2f, 0}}}}};
            g_soft = true;
            const bool ok = picture(soft, part, fog);
            g_soft = false;
            REQUIRE(ok && picture(plain, part, fog));
            const auto a = at(soft, 2, 2), b = at(plain, 2, 2);
            CHECK(a[0] + a[1] + a[2] > b[0] + b[1] + b[2] + 5);
            const bool under = s == Stage::Mist || s == Stage::Cloth || s == Stage::AirEarly || s == Stage::Cover;
            const bool good = under ? middle(soft)[1] > middle(plain)[1] + 5 : near(middle(soft), middle(plain));
            if (!good) std::printf("      stage %d: %d, without %d\n", static_cast<int>(s), middle(soft)[1], middle(plain)[1]);
            CHECK(good);
        }
}

NXTEST(stages_and_the_depth) {
    const auto grey = [](Stage s, float v) { return Step{s, Step::Paint, {v, v, v}}; };
    const auto sees = [](Stage s) { return Step{s, Step::Sees}; };
    const auto ground = [](Stage s) { return Step{s, Step::Ground}; };
    const auto water = [](float v) { return Step{Stage::Transparent, Step::Water, {}, v}; };
    const auto writes = [](Stage s, float v) { return Step{s, Step::Paint, kRed, v}; };
    struct Case { std::vector<Step> steps; Step same; };
    const Case cases[] = {
        {{sees(Stage::AirEarly)}, grey(Stage::AirEarly, kNear / kFar)},
        {{sees(Stage::Cover)}, grey(Stage::Cover, kNear / kFar)},
        {{sees(Stage::Figures)}, grey(Stage::Figures, kNear / kFar)},
        {{sees(Stage::FiguresLate)}, grey(Stage::FiguresLate, kNear / kFar)},
        {{writes(Stage::Marks, 0.5f), ground(Stage::FiguresLate)}, grey(Stage::FiguresLate, 0.5f)},
        // The light behind weapons goes by what is solid, with the marks before it.
        {{sees(Stage::Swung)}, grey(Stage::Swung, kNear / kFar)},
        {{writes(Stage::Marks, 0.5f), sees(Stage::Swung)}, grey(Stage::Swung, 0.5f)},
        {{writes(Stage::Marks, 0.5f), sees(Stage::Swung), {Stage::Air, Step::Nothing}}, grey(Stage::Swung, 0.5f)},
        {{writes(Stage::Marks, 0.5f), ground(Stage::Swung)}, grey(Stage::Swung, 0.5f)},
        {{sees(Stage::Swung), writes(Stage::MarksLate, 0.5f)}, writes(Stage::MarksLate, -1)},
        {{water(0.75f), sees(Stage::Swung)}, grey(Stage::Swung, kNear / kFar)},
        {{water(0.75f), writes(Stage::Marks, 0.5f), sees(Stage::Swung)}, grey(Stage::Swung, 0.5f)},
        {{water(0.75f), writes(Stage::Marks, 0.5f), sees(Stage::Swung), sees(Stage::Air)}, grey(Stage::Air, 0.75f)},
        // What marks write is in the depth of what is solid. What is in the air goes by the other one.
        {{writes(Stage::Marks, 0.5f), sees(Stage::Air)}, grey(Stage::Air, kNear / kFar)},
        {{writes(Stage::Marks, 0.5f), ground(Stage::Air)}, grey(Stage::Air, 0.5f)},
        {{sees(Stage::Air), writes(Stage::MarksLate, 0.5f), sees(Stage::MarksOver)}, grey(Stage::MarksOver, kNear / kFar)},
        {{writes(Stage::Marks, 0.5f), writes(Stage::MarksLate, 0.25f), ground(Stage::MarksOver)}, grey(Stage::MarksOver, 0.25f)},
        // See-through people. Those that the game draws into the depth first are in both, the lines around them only in that of what is solid.
        {{sees(Stage::Cloth)}, grey(Stage::Cloth, kNear / kFar)},
        {{writes(Stage::ClothDepth, 0.5f), sees(Stage::Cloth)}, grey(Stage::Cloth, 0.5f)},
        {{writes(Stage::ClothDepth, 0.5f), sees(Stage::Air)}, grey(Stage::Air, 0.5f)},
        {{writes(Stage::ClothDepth, 0.5f), ground(Stage::FiguresLate)}, grey(Stage::FiguresLate, 0.5f)},
        {{writes(Stage::ClothLines, 0.5f), sees(Stage::Air)}, grey(Stage::Air, kNear / kFar)},
        {{writes(Stage::ClothLines, 0.5f), ground(Stage::Air)}, grey(Stage::Air, 0.5f)},
        {{writes(Stage::ClothLines, 0.5f), writes(Stage::Marks, 0.25f), ground(Stage::Air)}, grey(Stage::Air, 0.25f)},
        {{writes(Stage::ClothLines, 0.5f), sees(Stage::MarksOver)}, grey(Stage::MarksOver, kNear / kFar)},
        {{water(0.75f), sees(Stage::Cloth)}, grey(Stage::Cloth, 0.75f)},
        {{water(0.75f), ground(Stage::Cloth)}, grey(Stage::Cloth, kNear / kFar)},
        {{water(0.75f), writes(Stage::ClothDepth, 0.5f), ground(Stage::Air)}, grey(Stage::Air, 0.5f)},
        {{water(0.75f), writes(Stage::ClothLines, 0.5f), sees(Stage::Air)}, grey(Stage::Air, 0.75f)},
        {{water(0.75f), writes(Stage::ClothLines, 0.5f), ground(Stage::Air)}, grey(Stage::Air, 0.5f)},
        {{water(0.75f), sees(Stage::ClothLines)}, grey(Stage::ClothLines, 0.75f)},
        // Water is only in that other one.
        {{water(0.75f), sees(Stage::Air)}, grey(Stage::Air, 0.75f)},
        {{water(0.75f), ground(Stage::Air)}, grey(Stage::Air, kNear / kFar)},
        {{water(0.75f), writes(Stage::Marks, 0.5f), sees(Stage::Air)}, grey(Stage::Air, 0.75f)},
        {{water(0.75f), writes(Stage::Marks, 0.5f), ground(Stage::Air)}, grey(Stage::Air, 0.5f)},
    };
    for (const Case& k : cases) {
        for (const bool two : {false, true}) {
            Picture got, same;
            REQUIRE(picture(got, {{"a", k.steps}}, false, two));
            REQUIRE(picture(same, {{"a", {k.same}}}, false, two));
            const auto g = middle(got), s = middle(same);
            CHECK(near(g, s));
            if (!near(g, s)) std::printf("      case %d: %d %d %d, not %d\n", static_cast<int>(&k - cases), g[0], g[1], g[2], s[0]);
        }
    }
}

// The depth is copied for the marks only where something comes after them that goes by the other one.
NXTEST(a_copy_of_the_depth_only_when_it_is_needed) {
    const auto nothing = [](Stage s) { return Step{s, Step::Nothing}; };
    const Step mark = {Stage::Marks, Step::Paint, kRed, 0.5f}, late = {Stage::MarksLate, Step::Paint, kRed, 0.5f};
    struct Case { std::vector<Step> steps; int copies; };
    const Case cases[] = {
        {{mark}, 0},
        {{mark, late}, 0},
        {{nothing(Stage::Air)}, 0},
        {{nothing(Stage::Air), late}, 0},
        {{nothing(Stage::FiguresLate), nothing(Stage::Air), late}, 0},
        {{nothing(Stage::Air), nothing(Stage::MarksOver)}, 0},
        {{mark, nothing(Stage::Swung)}, 0},
        {{mark, nothing(Stage::Swung), nothing(Stage::Air)}, 1},
        {{mark, nothing(Stage::Air)}, 1},
        {{mark, nothing(Stage::Air), late}, 1},
        {{mark, nothing(Stage::MarksOver)}, 1},
        {{late, nothing(Stage::MarksOver)}, 1},
        {{nothing(Stage::Air), late, nothing(Stage::MarksOver)}, 1},
        {{nothing(Stage::ClothDepth), nothing(Stage::Cloth), nothing(Stage::Air)}, 0},
        {{nothing(Stage::Cloth), nothing(Stage::ClothLines)}, 1},
        {{nothing(Stage::Cloth), nothing(Stage::ClothLines), mark, nothing(Stage::Air), late}, 1},
    };
    for (const Case& k : cases) {
        Picture p;
        REQUIRE(picture(p, {{"a", k.steps}}));
        CHECK_EQ(p.copies, k.copies);
        if (p.copies != k.copies) std::printf("      case %d\n", static_cast<int>(&k - cases));
    }
    // The game's own markers may come between what is in the air and the rest, or not: nobody knows it when the frame begins.
    Picture held;
    REQUIRE(picture(held, {{"a", {nothing(Stage::Air)}}}, false, 2));
    CHECK_EQ(held.copies, 1);
}

// Without memory for the second depth both share one, and lines, which go only there, are left out. It is not asked for again in every frame.
NXTEST(no_memory_for_a_copy_of_the_depth) {
    for (const bool lines : {false, true}) {
        std::vector<std::string> log;
        Rig r;
        auto made = std::make_unique<Made>("a", std::vector<Step>{}, &log);
        Made& part = *made;
        r.own.add(std::move(made));
        REQUIRE(r.make());
        g_view = std::exchange(vkCreateImageView, view_or_none);
        const own::FrameScene scene = wall(false);
        const auto frame = [&](bool effect) {
            part.steps = {{lines ? Stage::Cloth : Stage::Marks, Step::Nothing}};
            if (effect) part.steps.push_back({lines ? Stage::ClothLines : Stage::Air, Step::Nothing});
            FrameInfo fi;
            if (!r.rend->begin_frame(&fi)) return -1;
            g_copies = 0;
            log.clear();
            const VkImageView v = r.own.record(fi.cmd, fi.slot, scene, {kW, kH}, true, VK_NULL_HANDLE, resolve);
            if (v) r.pass.record(fi.cmd, fi.view, fi.extent, v, {kW, kH}, nullptr, false);
            r.rend->end_frame();
            return v ? g_copies : -1;
        };
        CHECK_EQ(frame(false), 0);
        g_no_depths = 0;
        // There is a picture, without the copy. The second try is when the memory of pictures of another size would be back, the third long after that.
        const int soon = own::kSlots + 1;
        for (int i = 0; i < soon; ++i) CHECK_EQ(frame(true), 0);
        CHECK_EQ(g_no_depths, 1);
        CHECK_EQ(log.size(), lines ? 1u : 2u);
        if (!lines) {
            CHECK_EQ(frame(true), 0);
            CHECK_EQ(g_no_depths, 2);
        }
        g_no_depths = -1;
        int waited = lines ? soon : 1;
        while (waited < 1000 && !frame(true)) ++waited;
        CHECK_EQ(waited, lines ? soon : static_cast<int>(own::Targets::kAgainAfter));
        CHECK_EQ(frame(true), 1);
        CHECK_EQ(log.size(), 2u);
    }
}

// A cape in front of the wall, with a line around it or none, and an effect that starts and ends over a mark. What marks, the lens and the motion go by
// stays the same meanwhile.
NXTEST(the_ground_does_not_change_when_an_effect_starts) {
    constexpr float kLine = 0.75f;
    for (const bool line : {false, true}) for (const bool glass : {false, true}) {
        std::vector<std::array<int, 3>> seen;
        {                                     // one renderer at a time: they share the mesh
            std::vector<std::string> log;
            Rig r;
            auto made = std::make_unique<Made>("a", std::vector<Step>{}, &log);
            Made& part = *made;
            r.own.add(std::move(made));
            REQUIRE(r.make());
            const own::FrameScene scene = wall(false);
            for (const char* frame = "--mem-e-m"; *frame; ++frame) {
                const bool mark = *frame == 'm', effect = *frame == 'e';
                part.steps = {{Stage::Cloth, Step::Nothing}, {Stage::FiguresLate, Step::Ground}};
                if (line) part.steps.push_back({Stage::ClothLines, Step::Paint, kRed, kLine});
                if (glass) part.steps.push_back({Stage::Transparent, Step::Glass});
                if (mark || effect) part.steps.push_back({Stage::Marks, Step::Paint, kRed});
                if (effect) part.steps.push_back({Stage::Air, Step::Nothing});
                FrameInfo fi;
                REQUIRE(r.rend->begin_frame(&fi));
                Pixels px;
                uint32_t w = 0, h = 0;
                r.rend->capture_next_frame(&px, &w, &h);
                const VkImageView v = r.own.record(fi.cmd, fi.slot, scene, {kW, kH}, true, VK_NULL_HANDLE, resolve);
                if (v) r.pass.record(fi.cmd, fi.view, fi.extent, v, {kW, kH}, nullptr, false);
                r.rend->end_frame();
                REQUIRE(v != VK_NULL_HANDLE);
                REQUIRE(px.size() == size_t{kW} * kH * 4);
                const uint8_t* c = &px[(size_t{kH / 2} * kW + kW / 2) * 4];
                seen.push_back({c[0], c[1], c[2]});
            }
        }
        for (const auto& s : seen) CHECK(near(s, seen[0]));
        // The cape itself is not in it, but the wall behind.
        Picture same;
        const float v = line ? kLine : kNear / kFar;
        REQUIRE(picture(same, {{"a", {{Stage::FiguresLate, Step::Paint, {v, v, v}}}}}));
        CHECK(near(seen[0], middle(same)));
    }
}
