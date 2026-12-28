// SPDX-License-Identifier: GPL-3.0-or-later
// [gfx] own_renderer: what the game draws into its 3D scene for the player to read the board (cells, cursors, health bars) goes into our scene. Made-up
// frames through the NVN entry points and the replay: a scene of the game's with a depth, plain coloured draws between the marks, the finished picture.
// Two shaders are the ones of test_nvn_shaderint.cpp, and one is below, served from a shader cache of this file's own. Validation must report nothing.
#include <process.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <random>
#include <string>
#include <unordered_set>
#include <vector>

#include "nvn_app.h"
#include "nvn_impl.h"
#include "nvn_last_settings.h"
#include "nvn_own.h"
#include "nvn_shaders.h"
#include "nxrt/config.h"
#include "nxrt/own_effects.h"
#include "nxrt/own_scene.h"
#include "nxrt/own_takeover.h"
#include "own/own_part.h"
#include "own/own_pipelines.h"
#include "shaderint_spirv.inc"
NXTEST_GROUP(gfx_own_marks)

using namespace nxrt;
using namespace nxrt::nvn;
using namespace nvnapp;
namespace fs = std::filesystem;

namespace {
constexpr int kW = 64, kH = 48;
using Color = std::array<int, 3>;

struct Shader {
    std::vector<uint8_t> code, control;
    Shader(uint8_t seed, uint16_t stage) : code(0x100), control(0xe0) {
        for (size_t i = 0; i < code.size(); ++i) code[i] = static_cast<uint8_t>(seed * 37 + i * 5);
        const auto put = [&](size_t at, uint32_t v) { std::memcpy(control.data() + at, &v, 4); };
        put(0, be::kShaderControlMagic);
        put(4, 201);
        put(8, 20);
        put(0x38, 0x100);
        put(0x44, 0x100);
        std::memcpy(control.data() + 0x56, &stage, 2);
    }
};
Shader& vertex() { static Shader s(11, 0); return s; }
Shader& fragment() { static Shader s(12, 1); return s; }
Shader& reader() { static Shader s(13, 1); return s; }

// Of this test's own (glslc --target-env=vulkan1.3 -O0). The name is the runtime's for what is bound to texture slot 0:
//   layout(set = 2, binding = 72) uniform sampler2D fp_t_tcb_8;
//   layout(location = 0) out vec4 color;
//   void main() { color = vec4(textureLod(fp_t_tcb_8, vec2(0.01), 0.0).x, 0.0, 1.0, 1.0); }
constexpr uint32_t kReaderFs[] = {
    0x07230203, 0x00010600, 0x000d000b, 0x00000019, 0x00000000, 0x00020011, 0x00000001, 0x0006000b,
    0x00000001, 0x4c534c47, 0x6474732e, 0x3035342e, 0x00000000, 0x0003000e, 0x00000000, 0x00000001,
    0x0007000f, 0x00000004, 0x00000004, 0x6e69616d, 0x00000000, 0x00000009, 0x0000000d, 0x00030010,
    0x00000004, 0x00000007, 0x00030003, 0x00000002, 0x000001c2, 0x000a0004, 0x475f4c47, 0x4c474f4f,
    0x70635f45, 0x74735f70, 0x5f656c79, 0x656e696c, 0x7269645f, 0x69746365, 0x00006576, 0x00080004,
    0x475f4c47, 0x4c474f4f, 0x6e695f45, 0x64756c63, 0x69645f65, 0x74636572, 0x00657669, 0x00040005,
    0x00000004, 0x6e69616d, 0x00000000, 0x00040005, 0x00000009, 0x6f6c6f63, 0x00000072, 0x00050005,
    0x0000000d, 0x745f7066, 0x6263745f, 0x0000385f, 0x00040047, 0x00000009, 0x0000001e, 0x00000000,
    0x00040047, 0x0000000d, 0x00000021, 0x00000048, 0x00040047, 0x0000000d, 0x00000022, 0x00000002,
    0x00020013, 0x00000002, 0x00030021, 0x00000003, 0x00000002, 0x00030016, 0x00000006, 0x00000020,
    0x00040017, 0x00000007, 0x00000006, 0x00000004, 0x00040020, 0x00000008, 0x00000003, 0x00000007,
    0x0004003b, 0x00000008, 0x00000009, 0x00000003, 0x00090019, 0x0000000a, 0x00000006, 0x00000001,
    0x00000000, 0x00000000, 0x00000000, 0x00000001, 0x00000000, 0x0003001b, 0x0000000b, 0x0000000a,
    0x00040020, 0x0000000c, 0x00000000, 0x0000000b, 0x0004003b, 0x0000000c, 0x0000000d, 0x00000000,
    0x00040017, 0x0000000f, 0x00000006, 0x00000002, 0x0004002b, 0x00000006, 0x00000010, 0x3c23d70a,
    0x0005002c, 0x0000000f, 0x00000011, 0x00000010, 0x00000010, 0x0004002b, 0x00000006, 0x00000012,
    0x00000000, 0x00040015, 0x00000014, 0x00000020, 0x00000000, 0x0004002b, 0x00000014, 0x00000015,
    0x00000000, 0x0004002b, 0x00000006, 0x00000017, 0x3f800000, 0x00050036, 0x00000002, 0x00000004,
    0x00000000, 0x00000003, 0x000200f8, 0x00000005, 0x0004003d, 0x0000000b, 0x0000000e, 0x0000000d,
    0x00070058, 0x00000007, 0x00000013, 0x0000000e, 0x00000011, 0x00000002, 0x00000012, 0x00050051,
    0x00000006, 0x00000016, 0x00000013, 0x00000000, 0x00070050, 0x00000007, 0x00000018, 0x00000016,
    0x00000012, 0x00000017, 0x00000017, 0x0003003e, 0x00000009, 0x00000018, 0x000100fd, 0x00010038,
};
Shader& moving() { static Shader s(14, 1); return s; }

/*
; as kSpvPushFs, and row 2 of the same constants goes to a second colour. Assembled as those in shaderint_spirv.inc
               OpCapability Shader
               OpMemoryModel Logical GLSL450
               OpEntryPoint Fragment %main "main" %out0 %out1 %fp_c24
               OpExecutionMode %main OriginUpperLeft
               OpName %fp_c24 "fp_c24"
               OpDecorate %out0 Location 0
               OpDecorate %out1 Location 1
               OpDecorate %arr ArrayStride 16
               OpMemberDecorate %blk 0 Offset 0
               OpDecorate %blk Block
               OpDecorate %fp_c24 DescriptorSet 0
               OpDecorate %fp_c24 Binding 111
       %void = OpTypeVoid
         %fn = OpTypeFunction %void
        %int = OpTypeInt 32 1
       %uint = OpTypeInt 32 0
      %float = OpTypeFloat 32
    %v4float = OpTypeVector %float 4
    %uint_16 = OpConstant %uint 16
        %arr = OpTypeArray %v4float %uint_16
        %blk = OpTypeStruct %arr
      %u_blk = OpTypePointer Uniform %blk
       %u_v4 = OpTypePointer Uniform %v4float
     %out_v4 = OpTypePointer Output %v4float
     %fp_c24 = OpVariable %u_blk Uniform
       %out0 = OpVariable %out_v4 Output
       %out1 = OpVariable %out_v4 Output
      %int_0 = OpConstant %int 0
      %int_1 = OpConstant %int 1
      %int_2 = OpConstant %int 2
       %main = OpFunction %void None %fn
          %l = OpLabel
          %p = OpAccessChain %u_v4 %fp_c24 %int_0 %int_1
          %v = OpLoad %v4float %p
               OpStore %out0 %v
          %q = OpAccessChain %u_v4 %fp_c24 %int_0 %int_2
          %w = OpLoad %v4float %q
               OpStore %out1 %w
               OpReturn
               OpFunctionEnd
*/
const uint32_t kSpvMovingFs[] = {
    0x07230203, 0x00010600, 0x00070000, 0x00000019, 0x00000000, 0x00020011, 0x00000001, 0x0003000e,
    0x00000000, 0x00000001, 0x0008000f, 0x00000004, 0x00000001, 0x6e69616d, 0x00000000, 0x00000002,
    0x00000003, 0x00000004, 0x00030010, 0x00000001, 0x00000007, 0x00040005, 0x00000004, 0x635f7066,
    0x00003432, 0x00040047, 0x00000002, 0x0000001e, 0x00000000, 0x00040047, 0x00000003, 0x0000001e,
    0x00000001, 0x00040047, 0x00000005, 0x00000006, 0x00000010, 0x00050048, 0x00000006, 0x00000000,
    0x00000023, 0x00000000, 0x00030047, 0x00000006, 0x00000002, 0x00040047, 0x00000004, 0x00000022,
    0x00000000, 0x00040047, 0x00000004, 0x00000021, 0x0000006f, 0x00020013, 0x00000007, 0x00030021,
    0x00000008, 0x00000007, 0x00040015, 0x00000009, 0x00000020, 0x00000001, 0x00040015, 0x0000000a,
    0x00000020, 0x00000000, 0x00030016, 0x0000000b, 0x00000020, 0x00040017, 0x0000000c, 0x0000000b,
    0x00000004, 0x0004002b, 0x0000000a, 0x0000000d, 0x00000010, 0x0004001c, 0x00000005, 0x0000000c,
    0x0000000d, 0x0003001e, 0x00000006, 0x00000005, 0x00040020, 0x0000000e, 0x00000002, 0x00000006,
    0x00040020, 0x0000000f, 0x00000002, 0x0000000c, 0x00040020, 0x00000010, 0x00000003, 0x0000000c,
    0x0004003b, 0x0000000e, 0x00000004, 0x00000002, 0x0004003b, 0x00000010, 0x00000002, 0x00000003,
    0x0004003b, 0x00000010, 0x00000003, 0x00000003, 0x0004002b, 0x00000009, 0x00000011, 0x00000000,
    0x0004002b, 0x00000009, 0x00000012, 0x00000001, 0x0004002b, 0x00000009, 0x00000013, 0x00000002,
    0x00050036, 0x00000007, 0x00000001, 0x00000000, 0x00000008, 0x000200f8, 0x00000014, 0x00060041,
    0x0000000f, 0x00000015, 0x00000004, 0x00000011, 0x00000012, 0x0004003d, 0x0000000c, 0x00000016,
    0x00000015, 0x0003003e, 0x00000002, 0x00000016, 0x00060041, 0x0000000f, 0x00000017, 0x00000004,
    0x00000011, 0x00000013, 0x0004003d, 0x0000000c, 0x00000018, 0x00000017, 0x0003003e, 0x00000003,
    0x00000018, 0x000100fd, 0x00010038,
};

bool shaders_there() {
    static const bool ok = [] {
        static const struct Folder {      // others may run these tests at the same time
            fs::path path = fs::temp_directory_path() / ("nxrt_test_own_marks_" + std::to_string(_getpid()));
            ~Folder() {
                std::error_code gone;
                fs::remove_all(path, gone);
            }
        } folder;
        const fs::path dir = folder.path / "spirv";
        std::error_code ec;
        fs::create_directories(dir, ec);
        std::string list = "hash\tstage\tstatus\tresources\n";
        const auto add = [&](const Shader& s, const uint32_t* words, size_t bytes, const char* resources) {
            const std::string h = be::shader_hash(s.code.data(), static_cast<uint32_t>(s.code.size()));
            std::ofstream(dir / (h + ".spv"), std::ios::binary).write(reinterpret_cast<const char*>(words), static_cast<std::streamsize>(bytes));
            list += h + "\t-\tok\t" + resources + "\n";
        };
        add(vertex(), kSpvFullscreenVs, sizeof kSpvFullscreenVs, "");
        add(fragment(), kSpvPushFs, sizeof kSpvPushFs, "cb24=s0b111");
        add(reader(), kReaderFs, sizeof kReaderFs, "");
        add(moving(), kSpvMovingFs, sizeof kSpvMovingFs, "cb24=s0b111");
        std::ofstream(dir / "results.tsv", std::ios::binary) << list;
        const std::string d = dir.generic_string();
        _putenv_s("NXRT_NVN_SHADER_CACHE", d.c_str());
        config_set("nvn", "shader_cache", d.c_str());
        config_set("nvn", "shader_order", "");
        config_set("nvn", "shader_pack", "false");
        return fs::exists(dir / "results.tsv");
    }();
    return ok;
}

struct Vertex { float p[3], n[3]; };
struct Mesh {
    Vertex v[4] = {{{0, 0, 0}, {0, 0, 1}}, {{1, 0, 0}, {0, 0, 1}}, {{0, 1, 0}, {0, 0, 1}}, {{1, 1, 0}, {0, 0, 1}}};
    uint16_t index[6] = {0, 1, 2, 2, 1, 3};
};

// A box of the finished picture in one colour, in front of or behind something at a depth: 1 at the camera, 0 far away.
struct Box {
    int x, y, w, h;
    float color[4];
    float depth;
    NVNdepthFunc func = NVN_DEPTH_FUNC_GEQUAL;
    bool writes = false;
    bool over = false;                       // in a pass of its own, for what lies over what is in the air
    bool reads = false;                      // its colour is blue, and red as far as the game's depth is there, which it reads as a texture
    std::array<float, 4> motion = {};        // with moves: what it writes into the game's motion picture
    bool moves = false;
    bool mixes = false;                      // laid on by its alpha, which may be over 1, as the game's cells are. Not with moves
};

struct Rig {
    App app;
    std::unique_ptr<App::CmdBuf> cb;
    std::unique_ptr<Tex> scene, motion, numbers, depth, target;
    std::unique_ptr<Tex> mask;               // with crowd: the game's picture of where people are, white where the game drew it
    bool crowd = false;                      // a person of ours in the upper right quarter
    bool dots = false;                       // our square goes in dots, which takes a pipeline of its own ("the world, holes")
    bool gone = false;                       // with crowd: that person is not there
    enum class Others { None, Inside, First, Ends };
    Others others = Others::None;            // with crowd: that picture is of another graph, whose pass comes after this one's scene, or before it. It ends after this one
                                             // Ends: that picture is this one's, and another graph ends between it and the markers
    own::PassHabit mask_habit;
    bool numbered = false;                   // the second colour is the picture of numbers and not the motion
    own::SurfaceSettings surfaces;
    std::unique_ptr<NVNprogram> program, reading, mover;
    App::ShaderBlob vs, fs, rs, moving_fs;
    uint64_t depth_handle = 0;
    App::Buf mesh;
    abi::Caller<void(NVNcommandBuffer*, int, int, int, const void*)> push{0};
    int width = kW, height = kH;             // the game's scene
    std::vector<uint8_t> px;
    std::shared_ptr<own::Effects> effects;
    uint64_t view_id = 0;
    int jitter[2] = {};                      // how far the game's camera moves the scene in this frame, in its pixels, x right and y down
    be::gpu::OwnSkipped did;
    int early = 3;                           // [gfx] own_early_parts, as it is by default

    bool make(bool only = false, int scale = 1) {
        if (!shaders_there()) return false;
        config_set("gfx", "own_early_parts", std::to_string(early).c_str());
        config_set("gfx", "own_renderer", "true");
        config_set("gfx", "own_pipelines_wait", "true");
        config_set("gfx", "own_renderer_only", only ? "true" : "false");
        config_set("gfx", "own_renderer_view", "own");
        // A marker is not left out of the first frame because its shaders are still being compiled.
        config_set("nvn", "gpl_async", "false");
        config_set("nvn", "prewarm_wait", "true");
        own::configure();
        App::Opts o;
        o.width = kW;
        o.height = kH;
        if (!app.init(o)) { std::printf("    %s\n", app.error.c_str()); return false; }
        width = kW * scale;
        height = kH * scale;
        cb = app.make_cmdbuf();
        scene = app.make_texture_2d(NVN_FORMAT_RGBA16F, width, height, NVN_TEXTURE_FLAGS_COMPRESSIBLE);
        motion = app.make_texture_2d(NVN_FORMAT_RG16F, width, height, NVN_TEXTURE_FLAGS_COMPRESSIBLE);
        numbers = app.make_texture_2d(NVN_FORMAT_RGBA8, width, height, NVN_TEXTURE_FLAGS_COMPRESSIBLE);
        mask = app.make_texture_2d(NVN_FORMAT_RGBA8, width, height, NVN_TEXTURE_FLAGS_COMPRESSIBLE);
        mask_habit.blank = true;
        depth = app.make_texture_2d(NVN_FORMAT_DEPTH32F, width, height, NVN_TEXTURE_FLAGS_COMPRESSIBLE);
        target = app.make_texture_2d(NVN_FORMAT_RGBA8, kW, kH, NVN_TEXTURE_FLAGS_COMPRESSIBLE);
        vs = {vertex().code, vertex().control, "", "vertex"};
        fs = {fragment().code, fragment().control, "", "fragment"};
        program = app.make_program({&vs, &fs});
        rs = {reader().code, reader().control, "", "fragment"};
        reading = app.make_program({&vs, &rs});
        depth_handle = app.texture_handle(depth->id, app.make_nearest_sampler());
        moving_fs = {moving().code, moving().control, "", "fragment"};
        mover = app.make_program({&vs, &moving_fs});
        const Mesh m;
        mesh = app.make_buffer(sizeof m, &m);
        push = abi::Caller<void(NVNcommandBuffer*, int, int, int, const void*)>(proc_address("nvnCommandBufferPushGraphicsConstants"));
        return own::wanted() && cb && scene && motion && numbers && mask && depth && target && program && reading && mover;
    }
    ~Rig() {
        const auto v = app.validation();
        if (!v.first_error.empty()) std::printf("      first error: %s\n", v.first_error.c_str());
        CHECK_EQ(v.errors, 0ull);
        if (!numbered) CHECK_EQ(v.warnings, 0ull);        // else its shaders write a number where our picture has no place for one, which is allowed
        app.shutdown();
        config_set("gfx", "own_renderer", "false");
        config_set("gfx", "own_renderer_only", "false");
        config_set("gfx", "own_early_parts", "3");
        own::configure();
    }
    uint64_t command() const { return reinterpret_cast<uint64_t>(cb->obj.get()); }

    // Ours: a square over the lower left quarter of the picture, at half the depth. The camera is at 0, looks along -z and sees a right angle.
    std::shared_ptr<const own::FrameScene> world(bool fails = false) const {
        auto s = std::make_shared<own::Scene>();
        s->width = static_cast<uint32_t>(width);
        s->height = static_cast<uint32_t>(height);
        s->surfaces = surfaces;
        constexpr float kCamera[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 1, 0, 0, -1, 0};
        std::copy_n(kCamera, 16, s->view_projection);
        s->jitter[0] = 2.0f * static_cast<float>(jitter[0]) / static_cast<float>(width);
        s->jitter[1] = -2.0f * static_cast<float>(jitter[1]) / static_cast<float>(height);
        for (int i = 0; i < 2; ++i) s->view_projection[4 * i + 2] -= s->jitter[i];
        own::Geometry g;
        g.index_address = mesh.address + offsetof(Mesh, index);
        g.index_count = 6;
        g.position = {mesh.address, sizeof(Vertex) * 4, sizeof(Vertex), VK_FORMAT_R32G32B32_SFLOAT};
        g.normal = {mesh.address + 12, sizeof(Vertex) * 4 - 12, sizeof(Vertex), VK_FORMAT_R32G32B32_SFLOAT};
        own::Instance i;
        i.world[0] = i.world[5] = i.world[10] = 2;
        i.world[3] = i.world[7] = i.world[11] = -2;
        s->draws.push_back({g, 0, 1});
        if (dots) {
            s->materials.emplace_back();
            i.material_index = 0;
            s->draws[0].dots = own::dots(0.5f, true);
        }
        s->instances.push_back(i);
        if (fails) s->clear_draws = std::exchange(s->draws, {});   // nothing of it can be drawn
        s->view_id = view_id;
        auto f = std::make_shared<own::FrameScene>();
        f->world = std::move(s);
        f->effects = effects;
        if (!crowd || gone) return f;
        auto who = std::make_shared<own::Characters>();
        own::CharacterMesh mesh;
        mesh.skin.geometry = g;
        mesh.material_index = 0;
        mesh.pose.count = 1;
        who->materials.emplace_back();
        who->colors.emplace_back();
        who->colors.back().kind = own::CharacterColors::Kind::Cloth;
        who->bones.push_back({{{2, 0, 0, 0}, {0, 2, 0, 0}, {0, 0, 2, -2}}});
        who->meshes.push_back(mesh);
        f->characters = std::move(who);
        return f;
    }

    enum class Odd { None, Clears, NoEnd, TwoLists, NoDepth, Twice, NothingOfOurs, Lost, NotRead, Open, Switched };
    std::shared_ptr<own::GraphFrame> last;   // the graph of the last frame
    // The game's own frame: a red scene, the boxes on it, a green finished picture. So whatever is red or green was not ours.
    bool frame(const std::vector<Box>& boxes, Odd odd = Odd::None) {
        auto& api = app.api;
        NVNcommandBuffer* c = cb->obj.get();
        const int idx = app.acquire();
        std::vector<NVNcommandHandle> lists;
        api.nvnCommandBufferBeginRecording(c);
        api.nvnCommandBufferSetTexturePool(c, app.tex_pool.get());
        api.nvnCommandBufferSetSamplerPool(c, app.smp_pool.get());
        const auto graph = own::new_graph_frame(), whose = others == Others::Inside || others == Others::First ? own::new_graph_frame() : graph;
        last = graph;
        const bool not_read = odd == Odd::NotRead || odd == Odd::Switched;
        if (!not_read) own::scene_read(*graph);
        if (whose != graph) own::scene_read(*whose);
        const auto ends = [&](const std::shared_ptr<own::GraphFrame>& g) {
            CHECK(own::put_mark(command(), own::Mark::Finishing, g));
            NVNtexture* its[] = {target->obj.get()};   // as each pass of the game does: from that it is known where ours will go
            api.nvnCommandBufferSetRenderTargets(c, 1, its, nullptr, nullptr, nullptr);
            CHECK(own::put_mark(command(), own::Mark::Finished, g));
            CHECK(own::put_mark(command(), own::Mark::Place, g, world()));
            own::graph_recorded(*g);
        };
        const auto people = [&] {
            NVNtexture* m[] = {mask->obj.get()};
            const float white[4] = {1, 1, 1, 1};
            CHECK(own::put_mark(command(), own::Mark::SceneBegin, whose, nullptr, &mask_habit));
            api.nvnCommandBufferSetRenderTargets(c, 1, m, nullptr, nullptr, nullptr);
            api.nvnCommandBufferSetScissor(c, 0, 0, width, height);   // as each pass of the game does: the last one of the frame before had the window's
            api.nvnCommandBufferClearColor(c, 0, white, NVN_CLEAR_COLOR_MASK_RGBA);
            CHECK(own::put_mark(command(), own::Mark::SceneEnd, whose));
        };
        if (crowd && others == Others::First) people();
        CHECK(own::put_mark(command(), own::Mark::SceneBegin, graph));
        NVNtexture* t[] = {scene->obj.get()};
        const float red[4] = {1, 0, 0, 1}, green[4] = {0, 1, 0, 1};
        api.nvnCommandBufferSetRenderTargets(c, 1, t, nullptr, depth->obj.get(), nullptr);
        api.nvnCommandBufferSetViewport(c, 0, 0, width, height);
        api.nvnCommandBufferSetScissor(c, 0, 0, width, height);
        api.nvnCommandBufferClearColor(c, 0, red, NVN_CLEAR_COLOR_MASK_RGBA);
        api.nvnCommandBufferClearDepthStencil(c, 0, 1, 0, 0);
        CHECK(own::put_mark(command(), own::Mark::SceneEnd, graph));
        if (crowd && others != Others::First) {
            people();
            api.nvnCommandBufferSetRenderTargets(c, 1, t, nullptr, depth->obj.get(), nullptr);
        }
        if (odd == Odd::Lost) {              // all that follows is never submitted
            lists.push_back(api.nvnCommandBufferEndRecording(c));
            api.nvnCommandBufferBeginRecording(c);
        }
        if (others == Others::Ends) {
            const auto other = own::new_graph_frame();
            own::scene_read(*other);
            ends(other);
            api.nvnCommandBufferSetRenderTargets(c, 1, t, nullptr, depth->obj.get(), nullptr);
        }

        NVNblendState bs;
        NVNcolorState cs;
        NVNchannelMaskState ms;
        NVNpolygonState ps;
        NVNmultisampleState mss;
        api.nvnBlendStateSetDefaults(&bs);
        api.nvnColorStateSetDefaults(&cs);
        api.nvnChannelMaskStateSetDefaults(&ms);
        api.nvnPolygonStateSetDefaults(&ps);
        api.nvnPolygonStateSetCullFace(&ps, NVN_FACE_NONE);
        api.nvnMultisampleStateSetDefaults(&mss);
        api.nvnCommandBufferBindBlendState(c, &bs);
        const bool two = std::any_of(boxes.begin(), boxes.end(), [](const Box& b) { return b.moves; });
        if (two) {                           // blended, the second colour would keep what is there
            NVNblendState second;
            api.nvnBlendStateSetDefaults(&second);
            api.nvnBlendStateSetBlendTarget(&second, 1);
            api.nvnBlendStateSetBlendFunc(&second, NVN_BLEND_FUNC_ZERO, NVN_BLEND_FUNC_ONE, NVN_BLEND_FUNC_ZERO, NVN_BLEND_FUNC_ONE);
            api.nvnCommandBufferBindBlendState(c, &second);
            api.nvnColorStateSetBlendEnable(&cs, 1, 1);
        }
        api.nvnCommandBufferBindColorState(c, &cs);
        api.nvnCommandBufferBindChannelMaskState(c, &ms);
        api.nvnCommandBufferBindPolygonState(c, &ps);
        api.nvnCommandBufferBindMultisampleState(c, &mss);
        for (const bool over : {false, true}) {
            if (std::none_of(boxes.begin(), boxes.end(), [&](const Box& b) { return b.over == over; })) continue;
            CHECK(own::put_mark(command(), over ? own::Mark::MarksOver : own::Mark::Marks, graph));
            if (odd == Odd::Clears) api.nvnCommandBufferClearDepthStencil(c, 0, 1, 0, 0);
            if (odd == Odd::NoDepth) api.nvnCommandBufferSetRenderTargets(c, 1, t, nullptr, nullptr, nullptr);
            NVNtexture* both[] = {scene->obj.get(), (numbered ? numbers : motion)->obj.get()};
            if (two) api.nvnCommandBufferSetRenderTargets(c, 2, both, nullptr, depth->obj.get(), nullptr);
            for (const Box& b : boxes) {
                if (b.over != over) continue;
                if (!two) {
                    NVNblendState mix;
                    api.nvnBlendStateSetDefaults(&mix);
                    api.nvnBlendStateSetBlendFunc(&mix, NVN_BLEND_FUNC_SRC_ALPHA, NVN_BLEND_FUNC_ONE_MINUS_SRC_ALPHA, NVN_BLEND_FUNC_ONE, NVN_BLEND_FUNC_ZERO);
                    api.nvnColorStateSetBlendEnable(&cs, 0, b.mixes);
                    api.nvnCommandBufferBindBlendState(c, &mix);
                    api.nvnCommandBufferBindColorState(c, &cs);
                }
                NVNdepthStencilState ds;
                api.nvnDepthStencilStateSetDefaults(&ds);
                api.nvnDepthStencilStateSetDepthTestEnable(&ds, 1);
                api.nvnDepthStencilStateSetDepthWriteEnable(&ds, b.writes);
                api.nvnDepthStencilStateSetDepthFunc(&ds, b.func);
                api.nvnCommandBufferBindDepthStencilState(c, &ds);
                api.nvnCommandBufferSetDepthRange(c, b.depth, b.depth);
                const int s = width / kW;
                if (jitter[0] || jitter[1]) api.nvnCommandBufferSetViewport(c, b.x * s + jitter[0], b.y * s + jitter[1], b.w * s, b.h * s);
                else api.nvnCommandBufferSetScissor(c, b.x * s, b.y * s, b.w * s, b.h * s);
                api.nvnCommandBufferBindProgram(c, b.reads ? reading.get() : b.moves ? mover.get() : program.get(), NVN_SHADER_STAGE_VERTEX_BIT | NVN_SHADER_STAGE_FRAGMENT_BIT);
                if (b.reads) api.nvnCommandBufferBindTexture(c, NVN_SHADER_STAGE_FRAGMENT, 0, depth_handle);
                push(c, 0, 16, sizeof b.color, b.color);
                if (b.moves) push(c, 0, 32, sizeof b.motion, b.motion.data());
                api.nvnCommandBufferDrawArrays(c, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3);
            }
            if (odd == Odd::TwoLists) {      // the pass goes on in another recording
                lists.push_back(api.nvnCommandBufferEndRecording(c));
                api.nvnCommandBufferBeginRecording(c);
            }
            if (odd != Odd::NoEnd) CHECK(own::put_mark(command(), own::Mark::MarksEnd, graph));
        }
        api.nvnCommandBufferSetDepthRange(c, 0, 1);
        if (odd == Odd::Switched) {          // ours is not wanted up to here, and is again for the rest
            lists.push_back(api.nvnCommandBufferEndRecording(c));
            own::set_view(own::View::Game);
            api.nvnQueueSubmitCommands(app.queue.get(), static_cast<int>(lists.size()), lists.data());
            app.finish();
            own::set_view(own::View::Own);
            lists.clear();
            api.nvnCommandBufferBeginRecording(c);
        }

        const size_t used = api.nvnCommandBufferGetCommandMemoryUsed(c);
        CHECK(own::put_mark(command(), own::Mark::Finishing, graph));
        CHECK_EQ(api.nvnCommandBufferGetCommandMemoryUsed(c), used);
        t[0] = target->obj.get();
        api.nvnCommandBufferSetRenderTargets(c, 1, t, nullptr, nullptr, nullptr);
        api.nvnCommandBufferSetViewport(c, 0, 0, kW, kH);
        api.nvnCommandBufferSetScissor(c, 0, 0, kW, kH);
        api.nvnCommandBufferClearColor(c, 0, green, NVN_CLEAR_COLOR_MASK_RGBA);
        CHECK(own::put_mark(command(), own::Mark::Finished, graph));
        auto placed = std::const_pointer_cast<own::FrameScene>(world(odd == Odd::NothingOfOurs));
        if (not_read) {                      // only what the game said of its view is known
            auto marks = std::make_shared<own::Scene>();
            marks->view_id = view_id;
            placed = std::make_shared<own::FrameScene>();
            placed->lost = std::move(marks);
        }
        CHECK(own::put_mark(command(), own::Mark::Place, graph, placed));
        if (odd != Odd::Open) own::graph_recorded(*graph);   // else the first part of the frame is submitted while the rest is recorded
        if (whose != graph) ends(whose);
        const NVNcopyRegion all = {0, 0, 0, kW, kH, 1};
        api.nvnCommandBufferCopyTextureToTexture(c, target->obj.get(), nullptr, &all, app.window_textures[idx]->obj.get(), nullptr, &all, 0);
        app.finish();
        be::gpu::own_skipped() = {};
        lists.push_back(api.nvnCommandBufferEndRecording(c));
        api.nvnQueueSubmitCommands(app.queue.get(), odd == Odd::Lost ? 1 : static_cast<int>(lists.size()), lists.data());
        app.finish();
        if (odd == Odd::Lost) CHECK(be::gpu::own_mask_held_for_test());
        did = be::gpu::own_skipped();
        if (odd == Odd::Twice) {             // the same recording again: it is the game's alone, and its markers go where they went
            api.nvnQueueSubmitCommands(app.queue.get(), static_cast<int>(lists.size()), lists.data());
            app.finish();
        }
        return app.present_and_capture(idx, &px);
    }
    // One present without a graph.
    bool nothing() {
        const int idx = app.acquire();
        const float black[4] = {0, 0, 0, 1};
        app.api.nvnCommandBufferBeginRecording(cb->obj.get());
        NVNtexture* t[] = {app.window_textures[idx]->obj.get()};
        app.api.nvnCommandBufferSetRenderTargets(cb->obj.get(), 1, t, nullptr, nullptr, nullptr);
        app.api.nvnCommandBufferSetScissor(cb->obj.get(), 0, 0, kW, kH);
        app.api.nvnCommandBufferClearColor(cb->obj.get(), 0, black, NVN_CLEAR_COLOR_MASK_RGBA);
        app.end_and_submit(*cb);
        app.finish();
        return app.present_and_capture(idx, &px);
    }
    // How many frames it takes until done() says so. -1: a frame was not shown, or it never did.
    template<class F> int frames_until(const std::vector<Box>& boxes, F done, int most = 80) {
        for (int n = 0; n < most; ++n) {
            if (!frame(boxes)) return -1;
            if (done()) return n;
        }
        return -1;
    }
    Color at(int x, int y) const {
        const uint8_t* p = &px[(static_cast<size_t>(y) * kW + x) * 4];
        return {p[0], p[1], p[2]};
    }
    // A texel of the game's picture of where people are, for a pixel of the finished picture. Outside a frame.
    std::array<int, 4> who_is_at(int x, int y) {
        auto& api = app.api;
        const App::Buf out = app.make_buffer(16);
        NVNcommandBuffer* c = cb->obj.get();
        const int s = width / kW;
        const NVNcopyRegion one = {x * s, y * s, 0, 1, 1, 1};
        api.nvnCommandBufferBeginRecording(c);
        api.nvnCommandBufferCopyTextureToBuffer(c, mask->obj.get(), nullptr, &one, out.address, 0);
        app.end_and_submit(*cb);
        app.finish();
        const uint8_t* p = reinterpret_cast<const uint8_t*>(out.ptr);
        return {p[0], p[1], p[2], p[3]};
    }
    // What the game's scene has in the middle of a box of the finished picture. Outside a frame.
    std::array<float, 3> theirs(int x, int y) {
        auto& api = app.api;
        const App::Buf out = app.make_buffer(16);
        NVNcommandBuffer* c = cb->obj.get();
        const int s = width / kW;
        const NVNcopyRegion one = {x * s, y * s, 0, 1, 1, 1};
        api.nvnCommandBufferBeginRecording(c);
        api.nvnCommandBufferCopyTextureToBuffer(c, scene->obj.get(), nullptr, &one, out.address, 0);
        app.end_and_submit(*cb);
        app.finish();
        std::array<float, 3> v = {};
        for (int i = 0; i < 3; ++i) {
            uint16_t h;
            std::memcpy(&h, out.ptr + 2 * i, 2);
            v[i] = h == 0 ? 0.0f : std::ldexp(1.0f + static_cast<float>(h & 1023) / 1024.0f, (h >> 10 & 31) - 15);
        }
        return v;
    }
};

bool close(const Color& a, const Color& b, int by = 2) { return std::abs(a[0] - b[0]) <= by && std::abs(a[1] - b[1]) <= by && std::abs(a[2] - b[2]) <= by; }

// Where a pink box lies: its middle and its size along both axes, from how much green it takes away in the light. The upscaler smooths its edges like all
// others, so no single pixel says where it ends.
struct Lies { float x, y, w, h; };
Lies lies(const Rig& r, int x0, int y0, int x1, int y1, int cx, int cy, const Color& under) {
    const auto light = [](int v) { return std::pow((static_cast<float>(v) / 255.0f + 0.055f) / 1.055f, 2.4f); };
    const auto axis = [&](int from, int to, auto at) {
        float sum = 0, mean = 0;
        for (int i = from; i < to; ++i) {
            const float share = std::clamp(1.0f - light(at(i)[1]) / light(under[1]), 0.0f, 1.0f);
            sum += share;
            mean += share * (static_cast<float>(i) + 0.5f);
        }
        return std::pair{sum > 0 ? mean / sum : 0.0f, sum};
    };
    const auto [x, w] = axis(x0, x1, [&](int i) { return r.at(i, cy); });
    const auto [y, h] = axis(y0, y1, [&](int i) { return r.at(cx, i); });
    return {x, y, w, h};
}
bool is_at(const Lies& l, float x, float y, float w, float h) {
    const bool ok = std::abs(l.x - x) < 0.25f && std::abs(l.y - y) < 0.25f && std::abs(l.w - w) < 1.6f && std::abs(l.h - h) < 1.6f;
    if (!ok) std::printf("    a box at %.2f %.2f, %.2f x %.2f\n", static_cast<double>(l.x), static_cast<double>(l.y), static_cast<double>(l.w), static_cast<double>(l.h));
    return ok;
}
}  // namespace

// What stays of a pass that is left out: against the plain way, which writes down every record and goes over them from the back.
NXTEST(last_settings_as_the_plain_way) {
    struct Plain { const uint8_t* at; uint64_t key; bool samples; };
    std::mt19937_64 random(25);
    static uint8_t bytes[6000];
    be::gpu::LastSettings fast;              // one for all rounds, as in the replay
    size_t wrong = 0, most = 0, longest = 0;
    for (int round = 0; round < 400; ++round) {
        const size_t records = random() % std::size(bytes), things = 1 + random() % (round % 4 ? 90 : 1500);
        std::vector<Plain> plain;
        fast.clear();
        for (size_t i = 0; i < records; ++i) {
            const uint64_t what = random() % things, kind = random() % 40;
            const uint8_t* at = bytes + i;
            if (kind < 2) {
                plain.push_back({at, 0, kind == 1});
                fast.keep(at, kind == 1);
            } else {                         // keys as the replay makes them: an operation, and what it is about in one of three fields
                const uint64_t key = uint64_t{1} << 63 | (what % 60) << 52 | (what / 60) << (what % 3 == 0 ? 40 : what % 3 == 1 ? 28 : 16);
                plain.push_back({at, key, false});
                fast.set(key, at);
            }
        }
        std::unordered_set<uint64_t> seen;
        for (size_t i = plain.size(); i-- > 0;)
            if (plain[i].key && !seen.insert(plain[i].key).second) plain[i].at = nullptr;
        std::erase_if(plain, [](const Plain& p) { return !p.at; });
        const auto& got = fast.in_order();
        bool same = got.size() == plain.size();
        for (size_t i = 0; same && i < got.size(); ++i)
            same = got[i].at == plain[i].at && got[i].setting == (plain[i].key != 0) && got[i].samples == plain[i].samples;
        wrong += !same;
        most = std::max(most, seen.size());
        longest = std::max(longest, fast.longest_look());
    }
    CHECK_EQ(wrong, size_t{0});
    CHECK(most > 1000);                      // the table had to grow
    CHECK(longest <= 32);                    // with keys that lie together it was 90 and more
}

// On our scene and by our depth, wherever the game's markers are in front of, behind and beside something, at one size and at two.
NXTEST(markers_go_into_our_scene) {
    for (const int scale : {1, 2}) {
        Rig r;
        REQUIRE(r.make(false, scale));
        REQUIRE(r.frame({}));
        const Color sky = r.at(50, 40), square = r.at(20, 36);
        CHECK(!close(sky, square));
        const std::vector<Box> boxes = {
            {2, 26, 8, 6, {1, 0, 1, 1}, 0.4f},                                       // behind our square
            {12, 26, 8, 6, {1, 0, 1, 1}, 0.6f},                                      // in front of it
            {22, 26, 8, 6, {1, 1, 0, 1}, 0.4f, NVN_DEPTH_FUNC_LESS},                 // only where something is in front
            {40, 26, 8, 6, {1, 1, 0, 1}, 0.4f, NVN_DEPTH_FUNC_LESS},                 // ... and nothing is
            {40, 34, 8, 6, {1, 0, 1, 1}, 0.4f},                                      // beside the square
            {50, 26, 8, 6, {1, 0, 1, 1}, 0.7f, NVN_DEPTH_FUNC_ALWAYS, true},         // this one writes its depth
            {50, 26, 8, 6, {1, 1, 0, 1}, 0.6f},                                      // ... so this one is behind it
            {50, 34, 8, 6, {1, 1, 0, 1}, 0.6f},
            {2, 36, 8, 6, {0, 0, 1, 1}, 0.6f, NVN_DEPTH_FUNC_GEQUAL, false, true},   // over what is in the air
        };
        for (int i = 0; i < 12; ++i) {                                               // more frames than the renderer has slots
            REQUIRE(r.frame(boxes));
            const Color pink = r.at(16, 29), yellow = r.at(54, 37), blue = r.at(6, 39);
            CHECK(close(r.at(6, 29), square));
            CHECK(!close(pink, square) && pink[0] > 200 && pink[1] < 60 && pink[2] > 200);
            CHECK(close(r.at(26, 29), yellow));
            CHECK(close(r.at(44, 29), sky));
            CHECK(close(r.at(44, 37), pink));
            CHECK(close(r.at(54, 29), pink));
            CHECK(yellow[0] > 200 && yellow[1] > 200 && yellow[2] < 60);
            CHECK(blue[2] > 200 && blue[0] < 60);
            CHECK(is_at(lies(r, 10, 25, 21, 34, 16, 29, square), 16, 29, 8, 6));       // the box is where it should be
            CHECK(close(r.at(10, 29), square) && close(r.at(16, 33), square));
            CHECK(close(r.at(60, 10), sky) && close(r.at(20, 44), square));            // the rest is as without them
        }
        const auto v = r.theirs(16, 29);                                             // and the game's own scene has none
        CHECK(v[0] == 1.0f && v[2] == 0.0f);
        REQUIRE(r.frame({}));
        CHECK(close(r.at(16, 29), square) && close(r.at(44, 37), sky));
    }
}

// The game moves its camera a little in every frame, and ours does not or in its own way: a marker stays on the square that it belongs to.
NXTEST(markers_and_the_games_camera) {
    for (const int scale : {1, 2}) {
        Rig r;
        REQUIRE(r.make(false, scale));
        REQUIRE(r.frame({}));
        // The left and the lower edge of the box are the triangle's. The other two are only the viewport's end, which a driver may round outwards.
        // Intel's cards draw the lowest row a third weaker once the camera moves, as if that edge lay on the sampling points and were rounded to the other side.
        // A marker that goes with the camera changes it by all of its 57.
        const int lowest = r.app.dev->properties().vendorID == 0x8086 ? 20 : 8;
        using Edges = std::array<Color, 7>;
        const auto after = [&]() {           // after so many frames without a marker that nothing is left of the last one
            for (int i = 0; i < 50; ++i) CHECK(r.frame({}));
            for (int i = 0; i < 9; ++i) CHECK(r.frame({{12, 28, 8, 8, {1, 0, 1, 1}, 0.6f}}));
            return Edges{r.at(11, 32), r.at(12, 32), r.at(16, 35), r.at(16, 36), r.at(31, 25), r.at(32, 25), r.at(31, 23)};
        };
        const Edges still = after();
        CHECK(still[1][1] < still[0][1] - 10 && still[2][1] < still[3][1] - 10);
        for (const auto& [x, y] : {std::pair{4, 2}, std::pair{-6, 4}, std::pair{2, -4}}) {
            r.jitter[0] = x;
            r.jitter[1] = y;
            const Edges moved = after();
            for (size_t i = 0; i < moved.size(); ++i) {   // the last three are our own square's: it stands still
                const int by = i == 2 ? lowest : 8;
                if (!close(moved[i], still[i], by)) std::printf("    edge %zu: %d %d %d, not %d %d %d\n", i, moved[i][0], moved[i][1], moved[i][2], still[i][0], still[i][1], still[i][2]);
                CHECK(close(moved[i], still[i], by));
            }
        }
    }
}

// They have the brightness that the game gives them, whatever the exposure is, and leave that of the scene alone.
NXTEST(markers_are_not_exposed) {
    Color pink = {}, dim = {};
    struct Any { ~Any() { own::no_small_marks_for_test = false; } } const any;
    for (const float exposure : {1.0f, 0.02f, 0.0004f, 8.0f, 0.03f}) {
        own::no_small_marks_for_test = exposure == 0.03f;   // a card that cannot draw into the small format
        Rig r;
        r.effects = std::make_shared<own::Effects>();
        r.effects->exposure.automatic = false;
        r.effects->exposure.fixed = exposure;
        r.effects->bloom.strength = 0;
        REQUIRE(r.make());
        REQUIRE(r.frame({}));
        const Color sky = r.at(50, 10), square = r.at(20, 36);
        REQUIRE(r.frame({{40, 26, 8, 6, {0.5f, 0, 0.5f, 1}, 0.4f}, {40, 34, 8, 6, {400, 0, 400, 1}, 0.4f}, {52, 26, 8, 6, {0.05f, 0.05f, 0.05f, 1}, 0.4f, NVN_DEPTH_FUNC_GEQUAL, false, true}}));
        if (exposure == 1.0f) { pink = r.at(44, 29); dim = r.at(56, 29); }
        std::printf("    exposure %g: %d %d %d, %d %d %d\n", exposure, r.at(44, 29)[0], r.at(44, 29)[1], r.at(44, 29)[2], r.at(56, 29)[0], r.at(56, 29)[1], r.at(56, 29)[2]);
        CHECK(close(r.at(44, 29), pink) && close(r.at(56, 29), dim));
        CHECK(pink[0] > 80 && pink[0] < 250 && dim[0] > 10 && dim[0] < 120);
        CHECK(r.at(44, 37)[0] > 240);                                                // brighter than the scene can hold: white, not nothing
        CHECK(close(r.at(50, 10), sky) && close(r.at(20, 36), square));
    }
}

// The border of a range is a dark copy and then its colour, both laid on with a strength over 1. The dark copy leaves nothing of the ground, and no less than
// nothing: else the ground would shine through the colour. Beside it the scene keeps its last bit.
NXTEST(markers_laid_on_with_more_than_all) {
    const Box ground = {24, 10, 24, 28, {0.6f, 0.6f, 0.6f, 1}, 0.4f};
    const auto over = [](float r, float g, float b, float strength) { return Box{32, 18, 8, 12, {r, g, b, strength}, 0.4f, NVN_DEPTH_FUNC_GEQUAL, false, false, false, {}, false, true}; };
    int last = 0;                        // Intel's cards round the same colour now up and now down
    const auto picture = [&](const std::vector<Box>& boxes) {
        Rig r;
        r.effects = std::make_shared<own::Effects>();
        r.effects->exposure.automatic = false;
        r.effects->exposure.fixed = 1.3f;
        r.effects->bloom.strength = 0;
        if (!r.make() || !r.frame(boxes)) r.px.clear();
        if (r.app.dev && r.app.dev->properties().vendorID == 0x8086) last = 1;
        return r.px;
    };
    const auto plain = picture({}), whole = picture({ground, over(0.05f * 1.6f, 0.2f * 1.6f, 0.1f * 1.6f, 1)}),
               laid = picture({ground, over(0, 0, 0, 1.6f), over(0.05f, 0.2f, 0.1f, 1.6f)}), alone = picture({over(0, 0, 0, 1.6f), over(0.05f, 0.2f, 0.1f, 1.6f)});
    REQUIRE(!plain.empty() && !whole.empty() && !laid.empty() && !alone.empty());
    const auto at = [](const std::vector<uint8_t>& p, int x, int y) { const uint8_t* c = &p[(static_cast<size_t>(y) * kW + x) * 4]; return Color{c[0], c[1], c[2]}; };
    const Color want = at(whole, 36, 24), is = at(laid, 36, 24), dark = at(alone, 36, 24);
    std::printf("    over the ground %d %d %d, alone %d %d %d, in one %d %d %d\n", is[0], is[1], is[2], dark[0], dark[1], dark[2], want[0], want[1], want[2]);
    CHECK(close(is, want) && close(dark, want));
    // Beside it nothing changes: not to the last bit against marks that cannot be seen, and hardly against no marks, where the picture takes a shorter way.
    // Not looked at: the edge of our square in the lower left quarter, which each frame smooths from another place in its pixels.
    const auto unseen = picture({over(0, 0, 0, 0)});
    REQUIRE(!unseen.empty());
    for (const auto* p : {&unseen, &plain}) {
        int other = 0, most = 0;
        for (int y = 0; y < kH; ++y)
            for (int x = 0; x < kW; ++x) {
                const Color a = at(*p, x, y), b = at(alone, x, y);
                const bool edge = (x <= kW / 2 && std::abs(2 * y + 1 - kH) <= 1) || (y >= kH / 2 - 1 && std::abs(2 * x + 1 - kW) <= 1);
                if (edge || (x >= 28 && x < 44 && y >= 14 && y < 34) || a == b) continue;
                for (int i = 0; i < 3; ++i) most = std::max(most, std::abs(a[i] - b[i]));
                if (++other <= 100) std::printf("%s%d,%d", other == 1 ? "    not the same: " : " ", x, y);
            }
        if (other) std::printf(", by up to %d\n", most);
        CHECK(most <= (p == &plain ? 1 : last));
    }
}

// One that is brighter than our scene can hold is only white there: the glow around it stays a glow, and nothing else of the picture is lost.
NXTEST(markers_too_bright_for_the_scene) {
    Rig r;
    r.effects = std::make_shared<own::Effects>();
    r.effects->exposure.automatic = false;
    r.effects->exposure.fixed = 0.0004f;
    r.effects->bloom.strength = 0.05f;
    REQUIRE(r.make());
    REQUIRE(r.frame({}));
    const Color sky = r.at(10, 6), square = r.at(6, 40);
    for (int i = 0; i < 8; ++i) REQUIRE(r.frame({{50, 26, 8, 6, {400, 400, 400, 1}, 0.4f}}));
    std::printf("    far away %d %d %d, before %d %d %d\n", r.at(10, 6)[0], r.at(10, 6)[1], r.at(10, 6)[2], sky[0], sky[1], sky[2]);
    CHECK(r.at(54, 29)[0] > 240 && r.at(54, 29)[1] > 240);
    CHECK(close(r.at(10, 6), sky, 40) && close(r.at(6, 40), square, 40));
}

// What is in the air is over the cells and the cursors, and under what comes after it.
NXTEST(markers_and_what_is_in_the_air) {
    auto air = std::make_shared<own::Particles>();
    own::ParticleEmitter& of = air->emitters.emplace_back();
    air->kinds.push_back(std::make_shared<own::ParticleKind>());   // of.kind is 0
    of.first = 0;
    of.count = 1;
    of.time = 5;
    const float color[4] = {0.1f, 0.6f, 0.1f, 1};
    std::copy_n(color, 4, of.color[0]);
    own::Particle one = {};                  // a square of 25 by 19 pixels around (48, 28), at a depth of 0.8
    one.place[0] = 0.625f;
    one.place[1] = -0.2083f;
    one.place[2] = -1.25f;
    one.life = 10;
    for (float& v : one.size) v = 1;
    one.momentum = 1;
    one.axes = own::kNoAxes;
    air->particles.push_back(one);
    for (const int way : {0, 1, 2, 3}) {
        const bool only = way & 1, parts = way & 2;   // parts: the card gets the scene before the markers are drawn into it
        const uint64_t splits = be::gpu::split_count();
        Rig r;
        r.early = parts ? 7 : 0;
        r.effects = std::make_shared<own::Effects>();
        r.effects->exposure.automatic = false;
        r.effects->bloom.strength = 0;
        REQUIRE(r.make(only));
        REQUIRE(r.frame({}));
        const Color sky = r.at(44, 29);
        r.effects = std::make_shared<own::Effects>(*r.effects);
        r.effects->particles = air;
        for (int i = 0; i < 3; ++i) REQUIRE(r.frame({}));
        const Color green = r.at(44, 29), square = r.at(20, 36);
        CHECK(!close(green, sky, 20) && green[1] > green[0] + 40);
        const Box under = {40, 26, 8, 6, {1, 0, 1, 1}, 0.9f}, beside = {40, 41, 8, 4, {1, 0, 1, 1}, 0.4f}, over = {50, 26, 8, 6, {1, 1, 0, 1}, 0.4f, NVN_DEPTH_FUNC_GEQUAL, false, true};
        for (const auto& boxes : {std::vector<Box>{under, beside, over}, std::vector<Box>{under, beside}, std::vector<Box>{over}}) {
            REQUIRE(r.frame(boxes));
            const bool below = !boxes[0].over, above = boxes.back().over;
            CHECK(close(r.at(44, 29), green));   // the first one is hidden, whether there is a second kind or not
            CHECK(close(r.at(44, 42), sky, 20) != below);
            CHECK(close(r.at(54, 29), green) != above);
            if (above) CHECK(r.at(54, 29)[0] > 200 && r.at(54, 29)[2] < 60);
            CHECK(close(r.at(20, 36), square));
        }
        // One that writes its depth, as a cursor does, hides nothing in the air behind it. The later kind over it is hidden by it as before.
        Box solid = under, behind = over, before = over;
        solid.writes = true;
        behind.x = before.x = 40;
        behind.depth = 0.85f;
        before.depth = 0.95f;
        REQUIRE(r.frame({solid}));
        CHECK(close(r.at(44, 29), green));
        REQUIRE(r.frame({solid, behind}));
        CHECK(close(r.at(44, 29), green));
        REQUIRE(r.frame({solid, before}));
        CHECK(r.at(44, 29)[0] > 200 && r.at(44, 29)[2] < 60);
        CHECK_EQ(be::gpu::split_count() > splits, parts);
    }
}

// The motion that a marker writes for itself is in our motion picture: it leaves a trail before a camera that stands still. One that writes none has none.
NXTEST(markers_that_move) {
    Rig r;
    r.effects = std::make_shared<own::Effects>();
    r.effects->exposure.automatic = false;
    r.effects->bloom.strength = 0;
    r.effects->shutter.open = 1.0f / 60;     // a trail is as long as the way of one frame
    REQUIRE(r.make());
    REQUIRE(r.frame({}));
    REQUIRE(r.frame({}));
    const Color sky = r.at(50, 10), square = r.at(20, 36);
    const auto box = [](float x, float y, bool moves) { return Box{38, 6, 16, 14, {1, 0, 1, 1}, 0.6f, NVN_DEPTH_FUNC_GEQUAL, true, false, false, {x, y, 0, 0}, moves}; };
    const auto pink = [&](int x, int y) { const Color c = r.at(x, y); return c[0] > 200 && c[1] < 60 && c[2] > 200; };
    REQUIRE(r.frame({box(0, 0, false)}));
    // The picture is smoothed: it shakes by less than half a pixel, and the outermost pixels of a marker have some of what lies beside it. So all this looks
    // two pixels further in.
    REQUIRE(pink(40, 13) && pink(51, 13) && pink(46, 8) && pink(46, 17));
    const Color whole = r.at(46, 13);
    for (const bool sideways : {true, false})
        for (const float way : {0.1f, -0.1f}) {
            for (int i = 0; i < 3; ++i) REQUIRE(r.frame({box(sideways ? way : 0, sideways ? 0 : way, true)}));
            // It is mixed with what lies where it came from. Rows go down, as the game's do in the same picture.
            const Color first = sideways ? r.at(40, 13) : r.at(46, 8), last = sideways ? r.at(51, 13) : r.at(46, 17);
            std::printf("    way %g %s: %d %d %d, %d %d %d\n", way, sideways ? "sideways" : "down", first[0], first[1], first[2], last[0], last[1], last[2]);
            CHECK(close(way > 0 ? first : last, whole));
            CHECK(!close(way > 0 ? last : first, whole, 20));
            CHECK(close(r.at(50, 40), r.at(60, 40)) && close(r.at(50, 26), sky, 40) && close(r.at(20, 36), square));
            // Beside it one whose shader writes no motion, in the same pass.
            Box still = box(0, 0, false);
            still.x = 4;
            still.w = 12;
            REQUIRE(r.frame({box(way, 0, true), still}));
            CHECK(pink(6, 13) && pink(13, 13) && pink(10, 8) && pink(10, 17));
        }
    REQUIRE(r.frame({box(0, 0, true)}));     // it stands still
    CHECK(pink(40, 13) && pink(51, 13));
}

// Time is turned back and the world has lost its colours. What the game gives the number 64 keeps its own.
NXTEST(markers_while_time_is_turned_back) {
    Rig r;
    r.numbered = true;
    r.surfaces.corners.strength = 1;         // so that there is a picture of the surfaces
    r.surfaces.corners.radius = 0.5f;
    r.effects = std::make_shared<own::Effects>();
    r.effects->exposure.automatic = false;
    r.effects->bloom.strength = 0;
    REQUIRE(r.make());
    const auto box = [](int x, float number) { return Box{x, 6, 10, 10, {1, 0, 1, 1}, 0.6f, NVN_DEPTH_FUNC_GEQUAL, true, false, false, {0, 0, 0, number}, true}; };
    Box none = box(48, 0);
    none.moves = false;                      // its shader writes no number
    const std::vector<Box> boxes = {box(20, 64 / 255.0f), box(34, 0), none};
    const auto pink = [&](int x) { const Color c = r.at(x, 11); return c[0] > 200 && c[1] < 60 && c[2] > 200; };
    const auto grey = [&](int x) { const Color c = r.at(x, 11); return std::abs(c[0] - c[1]) <= 3 && std::abs(c[2] - c[1]) <= 3; };
    for (const float progress : {0.0f, 1.0f, 0.0f}) {
        r.effects = std::make_shared<own::Effects>(*r.effects);
        r.effects->time_back.progress = progress;
        for (int i = 0; i < 3; ++i) REQUIRE(r.frame(boxes));
        std::printf("    progress %g: %d %d %d, %d %d %d, %d %d %d\n", progress, r.at(25, 11)[0], r.at(25, 11)[1], r.at(25, 11)[2], r.at(39, 11)[0], r.at(39, 11)[1], r.at(39, 11)[2],
                    r.at(53, 11)[0], r.at(53, 11)[1], r.at(53, 11)[2]);
        CHECK(pink(25));
        CHECK(progress ? grey(39) && grey(53) : pink(39) && pink(53));
    }
}

// Where it is not certain that ours is shown, or a pass does more than draw, they stay with the game's scene.
NXTEST(markers_that_stay_in_the_games_scene) {
    const std::vector<Box> box = {{40, 26, 8, 6, {1, 0, 1, 1}, 0.4f}};
    Rig r;
    REQUIRE(r.make());
    const auto there = [&] { const auto v = r.theirs(44, 29); return v[0] == 1.0f && v[2] == 1.0f; };
    const auto ours = [&] { const Color c = r.at(44, 29); return c[0] > 200 && c[1] < 60 && c[2] > 200; };
    REQUIRE(r.frame(box));                   // the first frame with ours
    CHECK(there() && !ours());
    REQUIRE(r.frame(box));
    CHECK(!there() && ours());
    for (const Rig::Odd odd : {Rig::Odd::Clears, Rig::Odd::NoEnd, Rig::Odd::TwoLists, Rig::Odd::NoDepth}) {
        REQUIRE(r.frame(box, odd));
        CHECK(there() && !ours());
        CHECK(!close(r.at(44, 29), {0, 255, 0}));   // the picture is ours all the same
    }
    REQUIRE(r.frame(box, Rig::Odd::Twice));
    CHECK(there());
    REQUIRE(r.frame({}, Rig::Odd::NothingOfOurs));    // ours could not be drawn: the next frame has to get it in again first
    REQUIRE(r.frame(box));
    CHECK(there() && !ours());
    REQUIRE(r.frame(box));
    CHECK(!there() && ours());
    own::set_view(own::View::Split);         // the game's half needs them
    REQUIRE(r.frame(box));
    CHECK(there());
    own::set_view(own::View::Game);
    REQUIRE(r.frame(box));
    CHECK(there() && close(r.at(44, 29), {0, 255, 0}));
    own::set_view(own::View::Own);           // and from here on ours has them at once
    REQUIRE(r.frame(box));
    CHECK(!there() && ours());
    r.target = r.app.make_texture_2d(NVN_FORMAT_RGBA8_SRGB, kW, kH, NVN_TEXTURE_FLAGS_COMPRESSIBLE);   // also where ours goes into a target of another kind
    REQUIRE(r.target);
    REQUIRE(r.frame(box));
    CHECK(!there() && ours());
}

// Ours is drawn and cannot be put into the game's picture, which stays: the markers of the next frames are in it.
NXTEST(markers_when_ours_does_not_go_in) {
    const std::vector<Box> box = {{40, 26, 8, 6, {1, 0, 1, 1}, 0.4f}};
    static VkResult why;
    struct Lacks {
        Lacks() { own::pipeline_result_for_test = [](const char* n) { return std::strcmp(n, "our picture under the menus") ? VK_SUCCESS : why; }; }
        ~Lacks() { own::pipeline_result_for_test = nullptr; }
    } const lacks;
    for (const VkResult v : {VK_ERROR_OUT_OF_DEVICE_MEMORY, VK_ERROR_UNKNOWN}) {
        why = v;
        Rig r;
        REQUIRE(r.make());
        for (int i = 0; i < 70; ++i) {
            REQUIRE(r.frame(box));
            const auto c = r.theirs(44, 29);
            CHECK(close(r.at(44, 29), {0, 255, 0}) && c[0] == 1.0f && c[2] == 1.0f);
        }
    }
}

// No memory for the pictures that markers need: the game's picture stays, with them, and does not go to and fro when they are away for a moment.
NXTEST(markers_without_memory) {
    static const char* none;
    static int asked;
    struct Shortage {
        Shortage() { gfx::allocation_result_for_test = [](const char* n) { return none && !std::strcmp(n, none) ? (++asked, VK_ERROR_OUT_OF_DEVICE_MEMORY) : VK_SUCCESS; }; }
        ~Shortage() { gfx::allocation_result_for_test = nullptr; }
    } const shortage;
    const std::vector<Box> box = {{40, 26, 8, 6, {1, 0, 1, 1}, 0.4f}, {40, 34, 8, 6, {0, 0, 1, 1}, 0.4f, NVN_DEPTH_FUNC_GEQUAL, false, true}};
    for (const bool only : {false, true}) {
        for (const char* name : {"own scene for the game's marks", "own scene before the game's marks"}) {
            none = name;
            asked = 0;
            Rig r;
            REQUIRE(r.make(only));
            const auto game = [&] { return close(r.at(44, 29), {0, 255, 0}) && close(r.at(20, 36), {0, 255, 0}); };
            for (int i = 0; i < 3; ++i) REQUIRE(r.frame({}));
            CHECK(!game());
            REQUIRE(r.frame(box));           // without the game's scene they are missing this once
            CHECK_EQ(game(), !only);
            int others = 0;
            for (int i = 1; i < 620; ++i) {
                const bool with = i % 50 < 40;
                REQUIRE(r.frame(with ? box : std::vector<Box>()));
                CHECK_EQ(r.did.passes, 0u);
                others += !game();
                if (i % 50 == 20) {
                    const auto a = r.theirs(44, 29), b = r.theirs(44, 37);
                    CHECK(a[0] == 1.0f && a[2] == 1.0f && b[0] == 0.0f && b[2] == 1.0f);
                }
                if (i == 290) CHECK_EQ(asked, 1);
            }
            CHECK_EQ(others, 0);
            CHECK_EQ(asked, 3);
            const int n = r.frames_until({}, [&] { return !game(); }, 400);
            CHECK_MSG(n > 270 && n < 310, std::to_string(n).c_str());
            REQUIRE(r.frame(box));
            CHECK_EQ(asked, 4);
            REQUIRE(r.frame(box));
            CHECK(game());
            none = nullptr;                  // there is memory again
            const auto ours = [&] { const Color a = r.at(44, 29), b = r.at(44, 37); return a[0] > 200 && a[1] < 60 && b[2] > 200 && b[1] < 60; };
            const int m = r.frames_until(box, [&] { return !game(); }, 400);
            CHECK_MSG(m > 270 && m < 310, std::to_string(m).c_str());
            CHECK(ours());                   // with them from its first frame on
            REQUIRE(r.frame(box));
            CHECK(ours());
        }
    }
}

// Ours is whole again and is held back for a while, so that the picture does not go to and fro. The markers stay in the game's picture up to the end of it,
// also after a present without a graph.
NXTEST(markers_while_ours_is_held_back) {
    const std::vector<Box> box = {{40, 26, 8, 6, {1, 0, 1, 1}, 0.4f}};
    struct Refused {
        Refused() {
            config_set("gfx", "own_world_depth_first", "false");
            own::pipeline_result_for_test = [](const char* n) { return std::strncmp(n, "the world, holes", 16) ? VK_SUCCESS : VK_ERROR_UNKNOWN; };
        }
        ~Refused() {
            config_set("gfx", "own_world_depth_first", "true");
            own::pipeline_result_for_test = nullptr;
        }
    } const refused;
    Rig r;
    REQUIRE(r.make());
    const auto game = [&] { return close(r.at(20, 10), {0, 255, 0}); };
    const auto show = [&](bool dots) { r.dots = dots; return r.frame(box); };
    for (int i = 0; i < 3; ++i) REQUIRE(show(false));
    CHECK(!game());
    for (int i = 0; i < 2; ++i) {            // the second time comes soon after ours was back
        REQUIRE(show(true));
        REQUIRE(show(true));
        CHECK(game());
        if (i) break;
        int n = 0;
        for (; n < 200 && game(); ++n) REQUIRE(show(false));
        CHECK(!game());
    }
    int held = 0;
    for (; held < 200; ++held) {
        REQUIRE(r.nothing());
        REQUIRE(show(false));
        const auto c = r.theirs(44, 29);
        const bool there = c[0] == 1.0f && c[2] == 1.0f;
        const Color a = r.at(44, 29);
        CHECK_EQ(there, game());             // in the one that is shown
        if (!game()) {
            CHECK(a[0] > 200 && a[1] < 60 && a[2] > 200);
            break;
        }
    }
    std::printf("    held back for %d scenes\n", held);
    CHECK_MSG(held > 10 && held < 100, std::to_string(held).c_str());
}

// Without the game's scene.
NXTEST(markers_without_the_games_scene) {
    const std::vector<Box> boxes = {{40, 26, 8, 6, {1, 0, 1, 1}, 0.4f}, {40, 34, 8, 6, {0, 0, 1, 1}, 0.4f, NVN_DEPTH_FUNC_GEQUAL, false, true}};
    Rig r;
    REQUIRE(r.make(true));
    REQUIRE(r.frame(boxes));
    CHECK_EQ(r.did.passes, 0u);
    for (int i = 0; i < 6; ++i) {
        REQUIRE(r.frame(boxes));
        CHECK_EQ(r.did.passes, 1u);
        CHECK(r.at(44, 29)[0] > 200 && r.at(44, 29)[1] < 60);
        CHECK(r.at(44, 37)[2] > 200 && r.at(44, 37)[0] < 60);
        CHECK(!close(r.at(20, 36), {0, 255, 0}));
    }
}

// A scene that was not read: its markers are in the game's picture, and those of the frame before are in ours. So our last picture stands in only without any.
NXTEST(markers_of_a_scene_that_was_not_read) {
    using own::Shown;
    Rig r;
    REQUIRE(r.make());
    r.view_id = 7;
    const std::vector<Box> box = {{40, 26, 8, 6, {1, 0, 1, 1}, 0.4f}}, over = {{40, 26, 8, 6, {1, 0, 1, 1}, 0.4f, NVN_DEPTH_FUNC_GEQUAL, false, true}};
    const Color green = {0, 255, 0};
    const auto shows = [&](const std::vector<Box>& boxes, Rig::Odd odd = Rig::Odd::None) {
        const uint32_t n = own::frame_number();
        CHECK(r.frame(boxes, odd));
        return own::shown_in(n);
    };
    const auto theirs = [&] { return close(r.at(60, 40), green, 2); };
    struct { const std::vector<Box> before, now; } cases[] = {{{}, {}}, {{}, box}, {{}, over}, {box, {}}, {box, box}, {over, over}};
    for (const auto& k : cases) {
        for (int i = 0; i < 4; ++i) CHECK(shows(k.before) == Shown::Ours && !theirs());
        const bool stands = k.before.empty() && k.now.empty();
        CHECK(shows(k.now, Rig::Odd::NotRead) == (stands ? Shown::StoodIn : Shown::NotRead));
        CHECK_EQ(theirs(), !stands);
        if (stands) {                        // and a marker in the second frame ends it
            CHECK(shows(box, Rig::Odd::NotRead) == Shown::NotRead && theirs());
        }
    }
    // Ours was switched off while the markers were drawn, and on again before the picture was finished.
    for (int i = 0; i < 4; ++i) CHECK(shows({}) == Shown::Ours && !theirs());
    CHECK(shows(box, Rig::Odd::Switched) == Shown::NotRead && theirs());
    // The graph is still being recorded when its markers come up: they are noted, and nobody asks for its scene, which that recording may be writing.
    CHECK(shows(box, Rig::Odd::Open) == Shown::Ours && r.last->scene && r.last->marked);
}

// The commands of a frame are thrown away in the middle of a marker pass: what the game draws in the next one is its own again.
NXTEST(markers_in_a_frame_that_is_thrown_away) {
    for (const bool only : {false, true}) {
        const std::vector<Box> box = {{40, 26, 8, 6, {1, 0, 1, 1}, 0.4f}};
        Rig r;
        REQUIRE(r.make(only));
        for (int i = 0; i < 3; ++i) REQUIRE(r.frame(box));
        const auto ours = [&] { const Color c = r.at(44, 29); return c[0] > 200 && c[1] < 60 && c[2] > 200; };
        CHECK(ours());
        be::gpu::own_marks_throw_for_test = true;
        r.frame(box);
        CHECK(!be::gpu::own_marks_throw_for_test);
        REQUIRE(r.frame(box));
        const auto v = r.theirs(44, 29);
        CHECK(v[0] == 1.0f && v[2] == 1.0f);
        CHECK(!ours() && !close(r.at(20, 36), {0, 255, 0}));
        CHECK(r.frames_until(box, ours) >= 0);
    }
}

// A marker that looks at the depth that it is tested against: in our scene that depth is no target of its draw, so it is read like any picture.
NXTEST(markers_that_read_the_games_depth) {
    for (const bool only : {false, true}) {
        const std::vector<Box> boxes = {{40, 26, 8, 6, {1, 0, 1, 1}, 0.4f}, {50, 26, 8, 6, {}, 0.7f, NVN_DEPTH_FUNC_GEQUAL, true, false, true}, {50, 26, 8, 6, {1, 1, 0, 1}, 0.6f}};
        Rig r;
        REQUIRE(r.make(only));
        for (int i = 0; i < 8; ++i) {
            REQUIRE(r.frame(boxes));
            if (!i) continue;
            const Color blue = r.at(54, 29);
            CHECK(blue[2] > 200 && blue[0] < 60 && blue[1] < 60);   // the game's depth is 0, and this box wrote its own, so the next is behind it
            CHECK(r.at(44, 29)[0] > 200);
        }
    }
}

// While a graph is recorded, the game's thread writes where its picture will be. Nobody looks at that before the graph says that it is over.
NXTEST(a_graph_that_is_still_recorded) {
    using be::gpu::OwnAhead;
    Rig r;
    REQUIRE(r.make());
    auto& api = r.app.api;
    NVNcommandBuffer* c = r.cb->obj.get();
    NVNtexture* t[] = {r.target->obj.get()};
    api.nvnCommandBufferBeginRecording(c);
    const auto graph = own::new_graph_frame();
    CHECK(own::put_mark(r.command(), own::Mark::Finishing, graph));
    api.nvnCommandBufferSetRenderTargets(c, 1, t, nullptr, nullptr, nullptr);
    CHECK(own::put_mark(r.command(), own::Mark::Finished, graph) && own::put_mark(r.command(), own::Mark::Place, graph, r.world()));
    CHECK(graph->goal.get() != nullptr);
    CHECK(be::gpu::own_ahead(*graph) == OwnAhead::No);
    CHECK(!be::gpu::own_goal(*graph, be::gpu::own_ahead(*graph)).texture);
    own::graph_recorded(*graph);
    CHECK(be::gpu::own_ahead(*graph) == OwnAhead::Later);
    CHECK(be::gpu::own_goal(*graph, be::gpu::own_ahead(*graph)).texture == graph->goal.get());
    api.nvnCommandBufferEndRecording(c);
}

// The game's picture of where people are, which its markers keep clear of: without the game's scene it has ours.
NXTEST(markers_know_where_our_people_are) {
    const std::vector<Box> box = {{40, 26, 8, 6, {1, 0, 1, 1}, 0.4f}};
    const std::array<int, 4> theirs = {255, 255, 255, 255}, person = {0, 0, 255, 255}, nobody = {};
    const auto places = std::array<std::array<int, 2>, 4>{{{kW * 3 / 4, kH / 4}, {kW / 4, kH / 4}, {kW / 4, kH * 3 / 4}, {kW * 3 / 4, kH * 3 / 4}}};   // the second and the last: sky. The third: our square
    for (const int scale : {1, 2}) {
        Rig r;
        r.crowd = true;
        r.surfaces.corners.strength = 1;     // so that there is a picture of the surfaces
        r.surfaces.corners.radius = 0.5f;
        REQUIRE(r.make(true, scale));
        REQUIRE(r.frame(box));               // the first frame has the game's scene
        for (const auto& p : places) CHECK(r.who_is_at(p[0], p[1]) == theirs);
        for (int i = 0; i < 3; ++i) {
            REQUIRE(r.frame(box));
            for (size_t k = 0; k < places.size(); ++k) {
                const auto got = r.who_is_at(places[k][0], places[k][1]);
                CHECK_MSG(got == (k ? nobody : person), std::to_string(k) + ": " + std::to_string(got[0]) + " " + std::to_string(got[1]) + " " + std::to_string(got[2]) + " " + std::to_string(got[3]));
            }
        }
        REQUIRE(r.frame({}));                // no markers, nobody asks
        CHECK(r.who_is_at(places[0][0], places[0][1]) == nobody);
        r.surfaces = {};                     // no dark corners and no contact shade: the markers ask for the picture all the same
        REQUIRE(r.frame(box));
        CHECK(r.who_is_at(places[0][0], places[0][1]) == person);
        r.gone = true;                       // they are gone: nobody is there, not whoever was there last
        REQUIRE(r.frame(box));
        CHECK(r.who_is_at(places[0][0], places[0][1]) == nobody);
        // Another graph in the same frame has a picture of its own people. Only one of the two has its scene left out and gets ours, so this one's people never come into
        // it: it stays the game's, or empty where the other one is that graph.
        r.gone = false;
        const auto is_there = [&] { return r.who_is_at(places[0][0], places[0][1]) == person; };
        r.others = Rig::Others::Ends;        // the other graph ends before this one's markers, whose picture of the people that leaves alone
        for (int i = 0; i < 3; ++i) {
            REQUIRE(r.frame(box));
            CHECK(is_there());
        }
        for (const bool first : {false, true}) {
            r.others = first ? Rig::Others::First : Rig::Others::Inside;
            REQUIRE(r.frame(box));
            for (const auto& p : places) {
                const auto got = r.who_is_at(p[0], p[1]);
                CHECK_MSG(got == (first ? nobody : theirs), std::to_string(first) + ": " + std::to_string(got[0]) + " " + std::to_string(got[1]) + " " + std::to_string(got[2]) + " " + std::to_string(got[3]));
            }
            r.others = Rig::Others::None;
            CHECK(r.frames_until(box, is_there) >= 0);
        }
        // Were that rule broken, nothing would be mixed: this graph keeps the game's picture. After that our last one is not of this scene any more. The other graph, whose
        // scene is left out, gets it all the same, as there is nothing better, and the picture of its people stays as empty as it is.
        const std::array<int, 2> spots[] = {{44, 29}, {54, 29}, {4, 4}, {kW - 5, kH - 5}};
        std::vector<Color> before;
        for (const auto& p : spots) before.push_back(r.at(p[0], p[1]));
        const Color pink = before[0], under = before[1];
        const std::vector<Box> another = {{50, 26, 8, 6, {1, 1, 0, 1}, 0.4f}};   // what this frame would show
        const uint32_t frame = own::frame_number();
        r.others = Rig::Others::First;
        be::gpu::own_turns_for_all_for_test = true;
        const bool shown = r.frame(another);
        be::gpu::own_turns_for_all_for_test = false;
        REQUIRE(shown);
        for (size_t i = 0; i < before.size(); ++i) CHECK(close(r.at(spots[i][0], spots[i][1]), before[i], 2));
        CHECK_MSG(own::shown_in(frame) == own::Shown::Older, own::shown_name(own::shown_in(frame)));
        for (const auto& p : places) CHECK(r.who_is_at(p[0], p[1]) == nobody);
        r.others = Rig::Others::None;
        CHECK(r.frames_until(another, is_there) > 1);
        (void)r.frame(another, Rig::Odd::Lost);   // its markers never come: the picture that was left empty for them is given back with the frame
        CHECK(!be::gpu::own_mask_held_for_test());
        CHECK(r.frames_until(another, is_there) >= 0);
        CHECK(!close(r.at(44, 29), pink, 40) && !close(r.at(54, 29), under, 40));   // it does look different
    }
}
