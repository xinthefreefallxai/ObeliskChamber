// SPDX-License-Identifier: GPL-3.0-or-later
// The translated shaders in the runtime, NVN2 parts (notes/shaderint.md): push constants (graphics constant bank 24 + slot, compute c[0]
// after its 0x10-byte header), the NVN2 compute table after the push words, and the texture and sampler pools as descriptor arrays.
// Meanings and the move of the pool arrays are checked on the reflection of test shaders (tests/gfx/shaderint_spirv.inc, written for these
// tests), push constants as recorded, and three scenes run the back end on the GPU with those shaders served from a shader cache this file
// writes (a code block per shader, its SPIR-V under the block's hash, a results.tsv record), read back by copy:
//   graphics push constants reach bank 24 at the pushed offset, keep the other bytes and persist across command buffers;
//   a compute shader with 28 push words finds its storage buffer after them and reads the pushed words and the work-group counts in c[0];
//   steps of [nvn] compute_memo are skipped while their output holds what they would compute, and only then;
//   a compute result that only the pool copy holds stays there over a picture of our own renderer;
//   a fragment shader samples the texture pool by handle through the 2D and the cube array, before and after an id is registered again,
//   and gets the dummy for a texture finalized while still registered;
//   a render target the pool samples is moved to its sampled layout again when the commands that moved it were dropped.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "nvn_app.h"
#include "nvn_cmd.h"
#include "nvn_gpu_internal.h"
#include "nvn_impl.h"
#include "nvn_own.h"
#include "nvn_pipeline.h"
#include "nvn_shaders.h"
#include "nxrt/config.h"
#include "nxrt/gauge.h"
#include "nxrt/memory.h"
#include "nxrt/write_watch.h"
#include "nxrt/own_scene.h"
#include "nxrt/own_takeover.h"
#include "shaderint_spirv.inc"
NXTEST_GROUP(gfx_nvn_shaderint)

using namespace nxrt::nvn;
using namespace nxrt::nvn::be;
using nvnapp::App;
namespace fs = std::filesystem;
namespace own = nxrt::own;
using nxrt::config_set;

#define REQUIRE_WHY(cond, why)                                                        \
    do {                                                                              \
        if (!(cond)) {                                                                \
            ::nxtest::fail(__FILE__, __LINE__, #cond, (why));                         \
            return;                                                                   \
        }                                                                             \
    } while (0)

namespace {

constexpr int kW = 16, kH = 16;

template <size_t N>
std::vector<uint32_t> spv(const uint32_t (&a)[N]) {
    return std::vector<uint32_t>(a, a + N);
}

// The module without its OpName instructions: the runtime then has only the binding numbers to go by.
std::vector<uint32_t> without_names(const std::vector<uint32_t>& w) {
    std::vector<uint32_t> out(w.begin(), w.begin() + 5);
    for (size_t i = 5; i < w.size();) {
        const uint32_t n = w[i] >> 16;
        if ((w[i] & 0xffff) != 5) out.insert(out.end(), w.begin() + static_cast<std::ptrdiff_t>(i), w.begin() + static_cast<std::ptrdiff_t>(i + n));
        i += n;
    }
    return out;
}

const DescriptorBinding* by_name(const ShaderReflection& r, const char* name) {
    for (const auto& b : r.bindings)
        if (b.name == name) return &b;
    return nullptr;
}

const DescriptorBinding* at(const ShaderReflection& r, uint32_t set, uint32_t binding) {
    for (const auto& b : r.bindings)
        if (b.set == set && b.binding == binding) return &b;
    return nullptr;
}

std::vector<std::string> tokens(const std::string& s) {
    std::vector<std::string> t;
    std::istringstream in(s);
    for (std::string x; in >> x;) t.push_back(x);
    std::sort(t.begin(), t.end());
    return t;
}

// A test shader as a game hands it in: a code block (its hash names the SPIR-V) and an NVN2 control section (version 201.20, 0xe0 bytes).
struct Block {
    std::vector<uint8_t> code, control;
    std::vector<uint32_t> spirv;
    std::string resources;   // its results.tsv record
};

void put32(std::vector<uint8_t>& v, size_t off, uint32_t x) { std::memcpy(v.data() + off, &x, 4); }
void put16(std::vector<uint8_t>& v, size_t off, uint16_t x) { std::memcpy(v.data() + off, &x, 2); }

// stage: 0 vertex, 1 fragment, 5 compute. Compute: `push_words` words of push constants, `ssbos` storage buffers and `images` images in its
// c[0] table.
Block make_block(uint8_t seed, int stage, std::vector<uint32_t> spirv, std::string resources, uint8_t push_words = 0, uint8_t ssbos = 0,
                 uint8_t images = 0) {
    Block b;
    b.code.resize(0x100);
    for (size_t i = 0; i < b.code.size(); ++i) b.code[i] = static_cast<uint8_t>(seed * 31 + i * 7);
    b.control.assign(0xe0, 0);
    put32(b.control, 0, kShaderControlMagic);
    put32(b.control, 4, 201);
    put32(b.control, 8, 20);
    put32(b.control, 0x38, 0x100);
    put32(b.control, 0x44, 0x100);
    put16(b.control, 0x56, static_cast<uint16_t>(stage));
    if (stage == 5) {
        for (int i = 0; i < 3; ++i) put32(b.control, 0x58 + 4 * i, 1);
        b.control[0xa9] = push_words;
        b.control[0xb2] = ssbos;
        b.control[0xb6] = images;
        put16(b.control, 0xba, static_cast<uint16_t>(0x10 + 4 * push_words + 0x10 * ssbos + 8 * images));
    }
    b.spirv = std::move(spirv);
    b.resources = std::move(resources);
    return b;
}

// The test shaders with the records the harness prints for them.
Block& vs_block() {
    static Block b = make_block(1, 0, spv(kSpvFullscreenVs), "");
    return b;
}
Block& push_fs_block() {
    static Block b = make_block(2, 1, spv(kSpvPushFs), "cb24=s0b111");
    return b;
}
Block& pool_fs_block() {
    static Block b = make_block(3, 1, spv(kSpvPoolFs), "cb3=s0b22 texTexture2D[c0:1073741824x65536]=s2b640 texNone[c0:1073741824x4096]=s2b641 "
                                                       "texTextureCube[c0:1073741824x65536]=s2b642");
    return b;
}
// storage buffer 0 after the 0x10-byte header and 28 push words: byte 0x80, word 0x20
Block& push_cs_block() {
    static Block b = make_block(4, 5, spv(kSpvPushCs), "cb0=s0b1 sb[c0+0x20]=s1b0", 28, 1);
    return b;
}
// a texture handle at word 36 = byte 0x90: with 28 push words and one storage buffer (0x80) that is image slot 0, not a texture slot
Block& imgtex_cs_block() {
    static Block b = make_block(5, 5, spv(kSpvImageTexCs), "sb[c0+0x20]=s1b0 texTexture2D[c0:36]=s2b0", 28, 1, 1);
    return b;
}
// one uniform block (descriptor at 0x10), one texture handle at 0x20 = word 8, one image handle at 0x28 = word 10
Block add_cs_with(uint8_t seed) {
    Block n = make_block(seed, 5, spv(kSpvAddCs), "cb3=s0b4 texTexture2D[c0:8]=s2b0 imgTexture2D[c0:10]=s3b0", 0, 0, 1);
    n.control[0xb1] = n.control[0xb3] = 1;
    put16(n.control, 0xba, 0x30);
    return n;
}
Block& add_cs_block() {
    static Block b = add_cs_with(6);
    return b;
}
// The same step under another name, which [nvn] compute_alternate lists too: of three frames it is recorded in one
Block& add_sometimes_cs_block() {
    static Block b = add_cs_with(8);
    return b;
}

// The same table with an image in the place of the texture: word 8 is the image it reads, word 10 the one it writes
Block& add_read_cs_block() {
    static Block b = [] {
        Block n = make_block(7, 5, spv(kSpvAddReadCs), "cb3=s0b4 imgTexture2D[c0:8]=s3b0 imgTexture2D[c0:10]=s3b1", 0, 0, 2);
        n.control[0xb1] = 0;
        n.control[0xb3] = 2;
        put16(n.control, 0xba, 0x30);
        return n;
    }();
    return b;
}

// The shader cache of these scenes, written once and made [nvn] shader_cache before the back end opens its cache (install_backend).
bool cache_ready() {
    static int state = -1;
    if (state >= 0) return state == 1;
    state = 0;
    const fs::path dir = fs::temp_directory_path() / "nxrt_test_shaderint" / "spirv";
    std::error_code ec;
    fs::remove_all(dir.parent_path(), ec);
    fs::create_directories(dir, ec);
    std::string tsv = "hash\tstage\tstatus\tresources\n";
    for (Block* b : {&vs_block(), &push_fs_block(), &pool_fs_block(), &push_cs_block(), &imgtex_cs_block(), &add_cs_block(), &add_read_cs_block(), &add_sometimes_cs_block()}) {
        const std::string h = shader_hash(b->code.data(), static_cast<uint32_t>(b->code.size()));
        std::ofstream(dir / (h + ".spv"), std::ios::binary).write(reinterpret_cast<const char*>(b->spirv.data()), static_cast<std::streamsize>(b->spirv.size() * 4));
        tsv += h + "\t-\tok\t" + b->resources + "\n";
    }
    std::ofstream(dir / "results.tsv", std::ios::binary) << tsv;
    if (!fs::exists(dir / "results.tsv")) return false;
    const std::string d = dir.generic_string();
    _putenv_s("NXRT_NVN_SHADER_CACHE", d.c_str());       // over test_main's work-folder default (the environment wins over the config)
    nxrt::config_set("nvn", "shader_cache", d.c_str());
    nxrt::config_set("nvn", "shader_order", "");      // no boot preload order file in the test's folder
    nxrt::config_set("nvn", "shader_pack", "false");
    const auto name = [](const Block& b) { return shader_hash(b.code.data(), static_cast<uint32_t>(b.code.size())).substr(0, 8); };
    _putenv_s("NXRT_NVN_COMPUTE_MEMO", (name(add_cs_block()) + "," + name(add_read_cs_block()) + "," + name(add_sometimes_cs_block())).c_str());
    _putenv_s("NXRT_NVN_COMPUTE_ALTERNATE", name(add_sometimes_cs_block()).c_str());
    _putenv_s("NXRT_NVN_COMPUTE_ALTERNATE_EVERY", "3");
    state = 1;
    return true;
}

using PushFn = void(NVNcommandBuffer*, int, int, int, const void*);
using PushDeferredFn = void(NVNcommandBuffer*, int, int, int, NVNbufferAddress);
template <class Sig>
abi::Caller<Sig> nvn2_proc(const char* name) {
    return abi::Caller<Sig>(proc_address(name));
}

App::ShaderBlob blob(const Block& b, const char* stage) { return App::ShaderBlob{b.code, b.control, "", stage}; }

// Render state at the NVN defaults with culling off.
struct States {
    NVNblendState bs;
    NVNcolorState cs;
    NVNchannelMaskState ms;
    NVNpolygonState ps;
    NVNdepthStencilState ds;
    NVNmultisampleState mss;
    void bind(App& app, NVNcommandBuffer* c) {
        auto& api = app.api;
        api.nvnBlendStateSetDefaults(&bs);
        api.nvnColorStateSetDefaults(&cs);
        api.nvnChannelMaskStateSetDefaults(&ms);
        api.nvnPolygonStateSetDefaults(&ps);
        api.nvnPolygonStateSetCullFace(&ps, NVN_FACE_NONE);
        api.nvnDepthStencilStateSetDefaults(&ds);
        api.nvnMultisampleStateSetDefaults(&mss);
        api.nvnCommandBufferBindBlendState(c, &bs);
        api.nvnCommandBufferBindColorState(c, &cs);
        api.nvnCommandBufferBindChannelMaskState(c, &ms);
        api.nvnCommandBufferBindPolygonState(c, &ps);
        api.nvnCommandBufferBindDepthStencilState(c, &ds);
        api.nvnCommandBufferBindMultisampleState(c, &mss);
    }
};

// One full-screen triangle with `prog` into `rt` (what `before` records comes first), copied into `out`; the texels after the queue is idle.
std::vector<uint8_t> render(App& app, NVNprogram* prog, nvnapp::Tex& rt, const App::Buf& out, const std::function<void(NVNcommandBuffer*)>& before) {
    auto cb = app.make_cmdbuf();
    if (!cb) return {};
    NVNcommandBuffer* c = cb->obj.get();
    auto& api = app.api;
    api.nvnCommandBufferBeginRecording(c);
    NVNtexture* t = rt.obj.get();
    api.nvnCommandBufferSetRenderTargets(c, 1, &t, nullptr, nullptr, nullptr);
    api.nvnCommandBufferSetViewport(c, 0, 0, kW, kH);
    api.nvnCommandBufferSetScissor(c, 0, 0, kW, kH);
    States st;
    st.bind(app, c);
    api.nvnCommandBufferBindProgram(c, prog, NVN_SHADER_STAGE_VERTEX_BIT | NVN_SHADER_STAGE_FRAGMENT_BIT);
    before(c);
    api.nvnCommandBufferDrawArrays(c, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3);
    api.nvnCommandBufferCopyTextureToBuffer(c, t, nullptr, nullptr, out.address, 0);
    app.end_and_submit(*cb);
    app.finish();
    return std::vector<uint8_t>(out.ptr, out.ptr + out.size);
}

// Every pixel within `tol` of (r, g, b) (and a, when a >= 0). Prints the first one that is not.
bool all_pixels(const std::vector<uint8_t>& px, int r, int g, int b, int a, int tol, const char* what) {
    if (px.size() < static_cast<size_t>(kW) * kH * 4) {
        std::printf("      %s: no picture\n", what);
        return false;
    }
    for (int i = 0; i < kW * kH; ++i) {
        const uint8_t* p = &px[static_cast<size_t>(i) * 4];
        if (std::abs(p[0] - r) > tol || std::abs(p[1] - g) > tol || std::abs(p[2] - b) > tol || (a >= 0 && std::abs(p[3] - a) > tol)) {
            std::printf("      %s: pixel %d is %d %d %d %d, want %d %d %d %d\n", what, i, p[0], p[1], p[2], p[3], r, g, b, a);
            return false;
        }
    }
    std::printf("      %s: all %d pixels %d %d %d\n", what, kW * kH, r, g, b);
    return true;
}

void fill(const nvnapp::Tex& t, uint8_t r, uint8_t g, uint8_t b) {
    uint8_t* p = t.memory();
    for (size_t i = 0; i + 4 <= t.size; i += 4) {
        p[i] = r;
        p[i + 1] = g;
        p[i + 2] = b;
        p[i + 3] = 255;
    }
}

// A 4x4 cube map (six faces), not registered.
std::unique_ptr<nvnapp::Tex> make_cube(App& app, NVNformat format = NVN_FORMAT_RGBA8) {
    auto t = std::make_unique<nvnapp::Tex>();
    t->obj = std::make_unique<NVNtexture>();
    std::memset(t->obj.get(), 0, sizeof(NVNtexture));
    auto& api = app.api;
    NVNtextureBuilder b;
    api.nvnTextureBuilderSetDevice(&b, app.device.get());
    api.nvnTextureBuilderSetDefaults(&b);
    api.nvnTextureBuilderSetTarget(&b, NVN_TEXTURE_TARGET_CUBEMAP);
    api.nvnTextureBuilderSetSize2D(&b, 4, 4);
    api.nvnTextureBuilderSetFormat(&b, format);
    const size_t size = api.nvnTextureBuilderGetStorageSize(&b), align = api.nvnTextureBuilderGetStorageAlignment(&b);
    t->pool = app.pool_main.get();
    t->offset = t->pool->take(size, std::max<size_t>(align, 256));
    t->size = size;
    t->width = t->height = 4;
    t->format = format;
    api.nvnTextureBuilderSetStorage(&b, t->pool->obj.get(), static_cast<ptrdiff_t>(t->offset));
    if (!api.nvnTextureInitialize(t->obj.get(), &b)) return nullptr;
    return t;
}

}  // namespace

// ---- meanings ----------------------------------------------------------------------------------------------------------

// c[0x18] is push constant slot 0, by name and (names stripped) by binding 91 + 14 * stage slot + (24 - 18).
NXTEST(bank_24_is_push_constant_slot_0) {
    for (bool named : {true, false}) {
        ShaderReflection r;
        const std::vector<uint32_t> w = named ? spv(kSpvPushFs) : without_names(spv(kSpvPushFs));
        REQUIRE(reflect_spirv(w.data(), w.size(), r));
        const DescriptorBinding* b = at(r, 0, 111);
        REQUIRE(b != nullptr);
        CHECK_EQ(static_cast<int>(b->nvn.source), static_cast<int>(NvnSource::PushConstants));
        CHECK_EQ(b->nvn.bank, 24);
        CHECK_EQ(b->nvn.index, 0);
    }
}

// The pool arrays get their meaning from the translator's "_cb0_40000000" names; make_shader_info moves them to kPoolSet (decorations and
// reflection) and keeps the translator's numbers for the harness record.
NXTEST(pool_arrays_mean_the_pools_and_move_to_their_set) {
    const Block& blk = pool_fs_block();
    ShaderReflection r;
    REQUIRE(reflect_spirv(blk.spirv.data(), blk.spirv.size(), r));
    const DescriptorBinding* t2d = by_name(r, "fp_t2d_cb0_40000000");
    const DescriptorBinding* cube = by_name(r, "fp_tcube_cb0_40000000");
    const DescriptorBinding* smp = by_name(r, "fp_s_cb0_40000000");
    const DescriptorBinding* c3 = by_name(r, "fp_c3");
    REQUIRE(t2d && cube && smp && c3);
    CHECK_EQ(static_cast<int>(t2d->nvn.source), static_cast<int>(NvnSource::TexturePoolArray));
    CHECK_EQ(static_cast<int>(cube->nvn.source), static_cast<int>(NvnSource::TexturePoolArray));
    CHECK_EQ(static_cast<int>(smp->nvn.source), static_cast<int>(NvnSource::SamplerPoolArray));
    CHECK_EQ(static_cast<int>(c3->nvn.source), static_cast<int>(NvnSource::UniformBlock));
    CHECK_EQ(t2d->count, kPoolTextureCount);
    CHECK_EQ(smp->count, kPoolSamplerCount);
    CHECK_EQ(pool_binding_of(*t2d), static_cast<int>(kPoolTex2D));
    CHECK_EQ(pool_binding_of(*cube), static_cast<int>(kPoolTexCube));
    CHECK_EQ(pool_binding_of(*smp), static_cast<int>(kPoolSamplers));

    ShaderInfo info;
    std::string err;
    REQUIRE_WHY(make_shader_info(blk.code.data(), blk.control.data(), blk.spirv, &blk.resources, info, &err), err.c_str());
    for (uint32_t b : {uint32_t(kPoolSamplers), uint32_t(kPoolTex2D), uint32_t(kPoolTexCube)}) CHECK(at(info.refl, kPoolSet, b) != nullptr);
    CHECK(at(info.refl, 2, 640) == nullptr);
    const DescriptorBinding* moved = at(info.refl, kPoolSet, kPoolTex2D);
    if (moved) {
        CHECK_EQ(moved->declared_set, 2u);
        CHECK_EQ(moved->declared_binding, 640u);
    }
    CHECK(tokens(describe_like_harness(info.refl)) == tokens(blk.resources));
    // the module's decorations say the same: the moved words reflect at kPoolSet
    ShaderReflection again;
    REQUIRE(reflect_spirv(info.spirv.data(), info.spirv.size(), again));
    CHECK(at(again, kPoolSet, kPoolTex2D) != nullptr && at(again, kPoolSet, kPoolTexCube) != nullptr && at(again, kPoolSet, kPoolSamplers) != nullptr);
    CHECK(at(again, 2, 640) == nullptr && at(again, 2, 641) == nullptr && at(again, 2, 642) == nullptr);
    // words read again (a stub whose SPIR-V was dropped) move with the moved reflection
    std::vector<uint32_t> reread = blk.spirv;
    ShaderReflection moved_refl = info.refl;
    CHECK(move_pool_arrays(reread, moved_refl));
    CHECK(reread == info.spirv);
    // a shape the pool set has no array for is refused
    ShaderReflection odd = r;
    for (auto& b : odd.bindings)
        if (b.nvn.source == NvnSource::TexturePoolArray) b.image.arrayed = true;
    std::vector<uint32_t> w = blk.spirv;
    CHECK(!move_pool_arrays(w, odd, &err));
}

// NVN2 compute: the storage buffer descriptors follow the header and control +0xa9 push words.
NXTEST(nvn2_compute_table_starts_after_the_push_words) {
    const Block& blk = push_cs_block();
    const ShaderControl sc = read_control(blk.control.data());
    CHECK_EQ(static_cast<int>(sc.c0_push_words), 28);
    CHECK_EQ(static_cast<int>(sc.c0_table_size), 0x90);
    struct Case { uint8_t push; const char* record; NvnSource source; int index; };
    const Case cases[] = {
        {28, "cb0=s0b1 sb[c0+0x20]=s1b0", NvnSource::StorageBuffer, 0},   // 0x10 + 0x70
        {0, "cb0=s0b1 sb[c0+0x4]=s1b0", NvnSource::StorageBuffer, 0},     // 0x10, no push words
        {28, "cb0=s0b1 sb[c0+0x4]=s1b0", NvnSource::Unknown, -1},         // inside the push words: no descriptor there
    };
    for (const Case& k : cases) {
        const Block b = make_block(9, 5, blk.spirv, k.record, k.push, 1);
        ShaderInfo info;
        std::string err;
        REQUIRE_WHY(make_shader_info(b.code.data(), b.control.data(), b.spirv, &b.resources, info, &err), err.c_str());
        const DescriptorBinding* s = by_name(info.refl, "cp_s0");
        const DescriptorBinding* c0 = by_name(info.refl, "cp_c0");
        REQUIRE(s && c0);
        CHECK_EQ(static_cast<int>(s->nvn.source), static_cast<int>(k.source));
        CHECK_EQ(s->nvn.index, k.index);
        CHECK_EQ(static_cast<int>(c0->nvn.source), static_cast<int>(NvnSource::DriverConstants));
    }
    // a texture whose handle word is an image slot reads that image (its handle: texture id, sampler 0)
    const Block& it = imgtex_cs_block();
    ShaderInfo info;
    std::string err;
    REQUIRE_WHY(make_shader_info(it.code.data(), it.control.data(), it.spirv, &it.resources, info, &err), err.c_str());
    const DescriptorBinding* t = by_name(info.refl, "cp_t_cb0_24");
    const DescriptorBinding* s = by_name(info.refl, "cp_s0");
    REQUIRE(t && s);
    CHECK_EQ(static_cast<int>(t->nvn.source), static_cast<int>(NvnSource::ImageBinding));
    CHECK_EQ(t->nvn.index, 0);
    CHECK_EQ(static_cast<int>(s->nvn.source), static_cast<int>(NvnSource::StorageBuffer));
}

// ---- recording ---------------------------------------------------------------------------------------------------------

// slot & 7, offset & 0xff, size clamped to 256 whole words, nothing under 4 bytes; the Deferred forms keep the address instead of data.
NXTEST(push_constants_are_recorded_as_the_driver_sends_them) {
    install();
    register_api_cmdbuf();
    register_api_cmd_work();
    auto gfx = nvn2_proc<PushFn>("nvnCommandBufferPushGraphicsConstants");
    auto cmp = nvn2_proc<PushFn>("nvnCommandBufferPushComputeConstants");
    auto gfx_deferred = nvn2_proc<PushDeferredFn>("nvnCommandBufferPushGraphicsConstantsDeferred");
    REQUIRE(gfx && cmp && gfx_deferred);
    NVNcommandBuffer c;
    std::memset(&c, 0, sizeof c);
    REQUIRE(abi::proc<PFNNVNCOMMANDBUFFERINITIALIZEPROC>("nvnCommandBufferInitialize")(&c, nullptr));
    abi::proc<PFNNVNCOMMANDBUFFERBEGINRECORDINGPROC>("nvnCommandBufferBeginRecording")(&c);
    uint8_t data[300];
    for (size_t i = 0; i < sizeof data; ++i) data[i] = static_cast<uint8_t>(i * 3);
    gfx(&c, 9, 0x104, 300, data);
    cmp(&c, 0, 0, 0x70, data);
    gfx(&c, 0, 0, 3, data);
    gfx(&c, 0, 0, 6, data);
    gfx_deferred(&c, 2, 8, 16, 0x12340000);
    const NVNcommandHandle h = abi::proc<PFNNVNCOMMANDBUFFERENDRECORDINGPROC>("nvnCommandBufferEndRecording")(&c);
    Ref<CmdList> list = handle_lookup(h);
    REQUIRE(list);
    RecordReader r(*list);
    struct Want { uint32_t compute, slot, offset, size; uint64_t address; };
    const Want want[] = {{0, 1, 4, 256, 0}, {1, 0, 0, 0x70, 0}, {0, 0, 0, 4, 0}, {0, 2, 8, 16, 0x12340000}};
    for (const Want& w : want) {
        REQUIRE(r.next());
        REQUIRE(r.op() == Op::PushConstants);
        const auto& p = r.payload<P_PushConstants>();
        CHECK_EQ(p.compute, w.compute);
        CHECK_EQ(p.slot, w.slot);
        CHECK_EQ(p.offset, w.offset);
        CHECK_EQ(p.size, w.size);
        CHECK_EQ(p.address, w.address);
        if (w.address) CHECK_EQ(r.size(), static_cast<uint32_t>(sizeof(RecHeader) + sizeof(P_PushConstants)));
        else CHECK(std::memcmp(r.blob<P_PushConstants>(), data, w.size) == 0);
    }
    CHECK(!r.next());
}

// ---- scenes on the GPU -------------------------------------------------------------------------------------------------

NXTEST(graphics_push_constants_reach_bank_24) {
    REQUIRE(cache_ready());
    App app;
    App::Opts o;
    o.width = kW;
    o.height = kH;
    REQUIRE_WHY(app.init(o), app.error.c_str());
    App::ShaderBlob vs = blob(vs_block(), "vertex"), fs = blob(push_fs_block(), "fragment");
    auto prog = app.make_program({&vs, &fs});
    REQUIRE(prog != nullptr);
    auto rt = app.make_texture_2d(NVN_FORMAT_RGBA8, kW, kH, 0, 1, false);
    REQUIRE(rt != nullptr);
    const App::Buf out = app.make_buffer(static_cast<size_t>(kW) * kH * 4);
    auto push = nvn2_proc<PushFn>("nvnCommandBufferPushGraphicsConstants");
    REQUIRE(push);
    const auto s0 = nxrt::nvn::backend_stats();
    // rows 0 and 1 of slot 0: the shader shows row 1
    const float rows[8] = {9, 9, 9, 9, 0.25f, 0.5f, 0.75f, 1.0f};
    auto px = render(app, prog.get(), *rt, out, [&](NVNcommandBuffer* c) { push(c, 0, 0, sizeof rows, rows); });
    CHECK(all_pixels(px, 64, 128, 191, 255, 1, "slot 0 rows 0 and 1"));
    // 16 bytes at offset 16 replace row 1; slot 1 (bank 25) leaves slot 0 alone
    const float red[4] = {1, 0, 0, 1}, green[4] = {0, 1, 0, 1};
    px = render(app, prog.get(), *rt, out, [&](NVNcommandBuffer* c) {
        push(c, 0, 16, sizeof red, red);
        push(c, 1, 16, sizeof green, green);
    });
    CHECK(all_pixels(px, 255, 0, 0, 255, 0, "row 1 at offset 16"));
    // nothing pushed: the constants stay as the last command buffer left them
    px = render(app, prog.get(), *rt, out, [](NVNcommandBuffer*) {});
    CHECK(all_pixels(px, 255, 0, 0, 255, 0, "kept across command buffers"));
    const auto s1 = nxrt::nvn::backend_stats();
    CHECK_EQ(s1.draws - s0.draws, 3ull);
    CHECK_EQ(s1.draws_skipped - s0.draws_skipped, 0ull);
    CHECK_EQ(app.validation().errors, 0ull);
}

NXTEST(compute_push_constants_and_the_table_after_them) {
    REQUIRE(cache_ready());
    App app;
    App::Opts o;
    o.width = kW;
    o.height = kH;
    REQUIRE_WHY(app.init(o), app.error.c_str());
    App::ShaderBlob cs = blob(push_cs_block(), "compute");
    auto prog = app.make_program({&cs});
    REQUIRE(prog != nullptr);
    const App::Buf sb = app.make_buffer(256);
    uint32_t* w = reinterpret_cast<uint32_t*>(sb.ptr);
    for (int i = 0; i < 64; ++i) w[i] = 0xFFFFFFFFu;
    uint32_t words[28];
    for (uint32_t i = 0; i < 28; ++i) words[i] = 0x1000 + i;
    auto push = nvn2_proc<PushFn>("nvnCommandBufferPushComputeConstants");
    REQUIRE(push);
    auto cb = app.make_cmdbuf();
    REQUIRE(cb != nullptr);
    NVNcommandBuffer* c = cb->obj.get();
    const auto s0 = nxrt::nvn::backend_stats();
    app.api.nvnCommandBufferBeginRecording(c);
    app.api.nvnCommandBufferBindProgram(c, prog.get(), NVN_SHADER_STAGE_COMPUTE_BIT);
    app.api.nvnCommandBufferBindStorageBuffer(c, NVN_SHADER_STAGE_COMPUTE, 0, sb.address, 256);
    push(c, 0, 0, sizeof words, words);
    app.api.nvnCommandBufferDispatchCompute(c, 3, 2, 1);
    app.end_and_submit(*cb);
    app.finish();
    const uint32_t want[7] = {0x1000, 0x1001, 3, 2, 1, 0x1000 + 27, 0xFFFFFFFFu};
    std::printf("    words 0..6: %x %x %x %x %x %x %x\n", w[0], w[1], w[2], w[3], w[4], w[5], w[6]);
    for (int i = 0; i < 7; ++i) CHECK_EQ(w[i], want[i]);
    const auto s1 = nxrt::nvn::backend_stats();
    CHECK_EQ(s1.dispatches - s0.dispatches, 1ull);
    CHECK_EQ(app.validation().errors, 0ull);
}

// The texture read through image slot 0 is the image bound with nvnCommandBufferBindImage.
NXTEST(compute_reads_its_image_through_the_image_slot) {
    REQUIRE(cache_ready());
    App app;
    App::Opts o;
    o.width = kW;
    o.height = kH;
    REQUIRE_WHY(app.init(o), app.error.c_str());
    App::ShaderBlob cs = blob(imgtex_cs_block(), "compute");
    auto prog = app.make_program({&cs});
    REQUIRE(prog != nullptr);
    auto img = app.make_texture_2d(NVN_FORMAT_RGBA8, 4, 4, NVN_TEXTURE_FLAGS_IMAGE, 1, false);
    REQUIRE(img != nullptr);
    fill(*img, 64, 128, 192);
    app.api.nvnTexturePoolRegisterImage(app.tex_pool.get(), 7, img->obj.get(), nullptr);
    const App::Buf sb = app.make_buffer(256);
    uint32_t* w = reinterpret_cast<uint32_t*>(sb.ptr);
    for (int i = 0; i < 64; ++i) w[i] = 0xFFFFFFFFu;
    auto cb = app.make_cmdbuf();
    REQUIRE(cb != nullptr);
    NVNcommandBuffer* c = cb->obj.get();
    app.api.nvnCommandBufferBeginRecording(c);
    app.api.nvnCommandBufferSetTexturePool(c, app.tex_pool.get());
    app.api.nvnCommandBufferSetSamplerPool(c, app.smp_pool.get());
    app.api.nvnCommandBufferBindProgram(c, prog.get(), NVN_SHADER_STAGE_COMPUTE_BIT);
    app.api.nvnCommandBufferBindStorageBuffer(c, NVN_SHADER_STAGE_COMPUTE, 0, sb.address, 256);
    app.api.nvnCommandBufferBindImage(c, NVN_SHADER_STAGE_COMPUTE, 0, app.api.nvnDeviceGetImageHandle(app.device.get(), 7));
    app.api.nvnCommandBufferDispatchCompute(c, 1, 1, 1);
    app.end_and_submit(*cb);
    app.finish();
    float r = 0, g = 0;
    std::memcpy(&r, &w[0], 4);
    std::memcpy(&g, &w[1], 4);
    std::printf("    texel (0, 0) through the image slot: %g %g\n", r, g);
    CHECK(std::fabs(r - 64.0f / 255.0f) < 1e-3f);
    CHECK(std::fabs(g - 128.0f / 255.0f) < 1e-3f);
    CHECK_EQ(app.validation().errors, 0ull);
}

// The queue refuses the next submission with commands, as without memory: so many times in a row. After the second time nothing of it runs.
static std::atomic<int> g_refuse{0};
static PFN_vkQueueSubmit2 g_real_submit = nullptr;
static VkResult VKAPI_CALL submit_or_refuse(VkQueue queue, uint32_t count, const VkSubmitInfo2* submits, VkFence fence) {
    if (count && submits->commandBufferInfoCount && g_refuse.load() > 0) {
        --g_refuse;
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    return g_real_submit(queue, count, submits, fence);
}
struct Refusals {                                // after the app's init and gone before its end
    Refusals() { g_real_submit = std::exchange(vkQueueSubmit2, submit_or_refuse); }
    ~Refusals() { vkQueueSubmit2 = g_real_submit; g_refuse = 0; }
};

// [nvn] compute_memo: two steps, base + a -> level 0 of an image, level 0 + b -> its level 1. A step is skipped while its output holds what it would
// compute, and not after its numbers, the texture, or anybody's write to the image changed. Whatever is skipped, both levels hold the right colours.
NXTEST(compute_steps_are_skipped_while_their_output_holds) {
    REQUIRE(cache_ready());
    App app;
    App::Opts o;
    o.width = kW;
    o.height = kH;
    REQUIRE_WHY(app.init(o), app.error.c_str());
    auto& api = app.api;
    App::ShaderBlob cs = blob(add_cs_block(), "compute");
    auto prog = app.make_program({&cs});
    REQUIRE(prog != nullptr);
    auto base = app.make_texture_2d(NVN_FORMAT_RGBA8, 8, 8, 0, 1, false), made = app.make_texture_2d(NVN_FORMAT_RGBA8, 8, 8, NVN_TEXTURE_FLAGS_IMAGE, 2, false);
    REQUIRE(base && made);
    fill(*base, 10, 10, 10);
    NVNtextureView level[2];
    for (int l = 0; l < 2; ++l) {
        api.nvnTextureViewSetDefaults(&level[l]);
        api.nvnTextureViewSetLevels(&level[l], l, 1);
        api.nvnTexturePoolRegisterImage(app.tex_pool.get(), 7 + l, made->obj.get(), &level[l]);
    }
    api.nvnTexturePoolRegisterTexture(app.tex_pool.get(), 5, base->obj.get(), nullptr);
    api.nvnTexturePoolRegisterTexture(app.tex_pool.get(), 6, made->obj.get(), &level[0]);
    const int smp = app.make_nearest_sampler();
    const App::Buf a = app.make_buffer(256), b = app.make_buffer(256), paint = app.make_buffer(256), out0 = app.make_buffer(256), out1 = app.make_buffer(256);
    const auto put = [](const App::Buf& to, int v) {
        const float f[4] = {static_cast<float>(v) / 255.0f, static_cast<float>(v) / 255.0f, static_cast<float>(v) / 255.0f, 0.0f};
        std::memcpy(to.ptr, f, sizeof f);
    };
    put(a, 20);
    put(b, 40);
    const NVNcopyRegion whole = {0, 0, 0, 8, 8, 1}, half = {0, 0, 0, 4, 4, 1};
    // One frame: `before`, the two steps, both levels read back. It should skip `skips` steps (kAny: as many as it likes) and leave the colours l0 and l1.
    constexpr uint64_t kAny = ~0ull;
    uint64_t did = 0;
    const auto frame = [&](const char* what, uint64_t skips, int l0, int l1, const std::function<void(NVNcommandBuffer*)>& before = {}) {
        auto cb = app.make_cmdbuf();
        if (!cb) return false;
        NVNcommandBuffer* c = cb->obj.get();
        const uint64_t skipped = gpu::compute_memo_skipped();
        api.nvnCommandBufferBeginRecording(c);
        api.nvnCommandBufferSetTexturePool(c, app.tex_pool.get());
        api.nvnCommandBufferSetSamplerPool(c, app.smp_pool.get());
        if (before) before(c);
        api.nvnCommandBufferBindProgram(c, prog.get(), NVN_SHADER_STAGE_COMPUTE_BIT);
        for (int step = 0; step < 2; ++step) {
            api.nvnCommandBufferBarrier(c, NVN_BARRIER_ORDER_PRIMITIVES_BIT | NVN_BARRIER_INVALIDATE_TEXTURE_BIT);
            api.nvnCommandBufferBindUniformBuffer(c, NVN_SHADER_STAGE_COMPUTE, 0, (step ? b : a).address, 256);
            api.nvnCommandBufferBindTexture(c, NVN_SHADER_STAGE_COMPUTE, 0, app.texture_handle(5 + step, smp));
            api.nvnCommandBufferBindImage(c, NVN_SHADER_STAGE_COMPUTE, 0, api.nvnDeviceGetImageHandle(app.device.get(), 7 + step));
            api.nvnCommandBufferDispatchCompute(c, 2u >> step, 2u >> step, 1);
        }
        api.nvnCommandBufferBarrier(c, NVN_BARRIER_ORDER_PRIMITIVES_BIT | NVN_BARRIER_INVALIDATE_TEXTURE_BIT);
        api.nvnCommandBufferCopyTextureToBuffer(c, made->obj.get(), &level[0], &whole, out0.address, 0);
        api.nvnCommandBufferCopyTextureToBuffer(c, made->obj.get(), &level[1], &half, out1.address, 0);
        app.end_and_submit(*cb);
        app.finish();
        did = gpu::compute_memo_skipped() - skipped;
        if (what) std::printf("    %s: skipped %llu, level 0 is %d, level 1 is %d\n", what, static_cast<unsigned long long>(did), out0.ptr[0], out1.ptr[0]);
        bool good = did == skips || skips == kAny;
        for (int i = 0; i < 64; ++i) good = good && std::abs(out0.ptr[i * 4] - l0) <= 1 && (i >= 16 || std::abs(out1.ptr[i * 4] - l1) <= 1);
        if (!good) std::printf("      want: skipped %lld, %d, %d; is %llu, %d, %d\n", static_cast<long long>(skips), l0, l1, static_cast<unsigned long long>(did), out0.ptr[0], out1.ptr[0]);
        return good;
    };
    const auto paint_into = [&](nvnapp::Tex& t, int v) {
        std::memset(paint.ptr, v, 256);
        return [&](NVNcommandBuffer* c) { api.nvnCommandBufferCopyBufferToTexture(c, paint.address, t.obj.get(), nullptr, &whole, NVN_COPY_FLAGS_NONE); };
    };
    CHECK(frame("first", 0, 30, 70));
    CHECK(frame("second", kAny, 30, 70));        // the first one brought both textures to the card, which counts as a write
    CHECK(frame("again", 2, 30, 70));
    put(b, 50);
    CHECK(frame("other numbers in the second step", 1, 30, 80));
    put(a, 30);
    CHECK(frame("other numbers in the first step", 0, 40, 90));
    put(a, 20);
    CHECK(frame("back to numbers of before", 0, 30, 80));
    CHECK(frame("again", 2, 30, 80));
    CHECK(frame("another texture", 0, 40, 90, paint_into(*base, 20)));
    CHECK(frame("again", 2, 40, 90));
    CHECK(frame("a copy into the image", 0, 40, 90, paint_into(*made, 200)));
    CHECK(frame("again", 2, 40, 90));
    // Numbers that the queue writes just before: memory does not hold them yet when the steps are recorded.
    CHECK(frame("numbers written by the queue", 1, 40, 100, [&](NVNcommandBuffer* c) {
        const float f[4] = {60.0f / 255.0f, 60.0f / 255.0f, 60.0f / 255.0f, 0.0f};
        api.nvnCommandBufferUpdateUniformBuffer(c, b.address, 256, 0, sizeof f, f);
    }));
    CHECK(frame("the frame after", 0, 40, 100));
    CHECK(frame("again", 2, 40, 100));
    // Its age: in 120 frames, the default of compute_memo_refresh, both steps run once, in the same frame.
    const uint64_t presents = gpu::counters().presents;
    int both = 0, one = 0;
    bool right = true;
    for (int i = 0; i < 120 && right; ++i) {
        gpu::counters().presents.fetch_add(1);
        right = frame(nullptr, kAny, 40, 100);
        both += did == 0;
        one += did == 1;
    }
    CHECK(right);
    CHECK_EQ(both, 1);
    CHECK_EQ(one, 0);
    gpu::compute_memo_forget();                  // a submission was dropped
    CHECK(frame("nothing is known", 0, 40, 100));
    // One that the queue refuses: the steps were recorded and never ran, so both levels still hold what was there, and the next frame makes them.
    {
        const Refusals refusals;
        put(a, 30);
        g_refuse = 1;
        CHECK(frame("refused once and taken then", 0, 50, 110));
        CHECK_EQ(g_refuse.load(), 0);
        CHECK(frame("again", 2, 50, 110));
        put(a, 20);
        CHECK(frame("back to numbers of before", 0, 40, 100));
        put(a, 30);
        g_refuse = 2;
        CHECK(frame("refused by the queue", 0, 40, 100));
        CHECK_EQ(g_refuse.load(), 0);
        CHECK(frame("the frame after a refused one", 0, 50, 110));
        CHECK(frame("again", 2, 50, 110));
        put(a, 20);
        CHECK(frame("back to numbers of before", 0, 40, 100));
    }
    CHECK(frame("again", 2, 40, 100));
    // [nvn] gpl_async puts draws off for a while after the count of presents changed, and the next test begins with another count.
    gpu::counters().presents = presents;
    CHECK(frame("the count of presents as before", kAny, 40, 100));
    while (gpu::gpl_frames_flowing()) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK_EQ(app.validation().errors, 0ull);
}

// The same with a second step that reads level 0 through a storage image, as steps that make smaller levels do: what a shader only reads is not its
// output. A step that reads the level it writes makes something new every time and is never skipped.
NXTEST(compute_steps_that_read_a_storage_image_are_skipped_too) {
    REQUIRE(cache_ready());
    App app;
    App::Opts o;
    o.width = kW;
    o.height = kH;
    REQUIRE_WHY(app.init(o), app.error.c_str());
    auto& api = app.api;
    App::ShaderBlob cs = blob(add_cs_block(), "compute"), cs_read = blob(add_read_cs_block(), "compute");
    auto first = app.make_program({&cs}), second = app.make_program({&cs_read});
    REQUIRE(first != nullptr && second != nullptr);
    auto base = app.make_texture_2d(NVN_FORMAT_RGBA8, 8, 8, 0, 1, false), made = app.make_texture_2d(NVN_FORMAT_RGBA8, 8, 8, NVN_TEXTURE_FLAGS_IMAGE, 2, false);
    REQUIRE(base && made);
    fill(*base, 10, 10, 10);
    NVNtextureView level[2];
    for (int l = 0; l < 2; ++l) {
        api.nvnTextureViewSetDefaults(&level[l]);
        api.nvnTextureViewSetLevels(&level[l], l, 1);
        api.nvnTexturePoolRegisterImage(app.tex_pool.get(), 7 + l, made->obj.get(), &level[l]);
    }
    api.nvnTexturePoolRegisterTexture(app.tex_pool.get(), 5, base->obj.get(), nullptr);
    const int smp = app.make_nearest_sampler();
    const App::Buf a = app.make_buffer(256), b = app.make_buffer(256), paint = app.make_buffer(256), out0 = app.make_buffer(256), out1 = app.make_buffer(256);
    const auto put = [](const App::Buf& to, int v) {
        const float f[4] = {static_cast<float>(v) / 255.0f, static_cast<float>(v) / 255.0f, static_cast<float>(v) / 255.0f, 0.0f};
        std::memcpy(to.ptr, f, sizeof f);
    };
    put(a, 20);
    put(b, 40);
    const NVNcopyRegion whole = {0, 0, 0, 8, 8, 1}, half = {0, 0, 0, 4, 4, 1};
    constexpr uint64_t kAny = ~0ull;
    int from = 7;                                // the image the second step reads: 7 is level 0, 8 the level it writes
    const auto frame = [&](const char* what, uint64_t skips, int l0, int l1, const std::function<void(NVNcommandBuffer*)>& before = {}) {
        auto cb = app.make_cmdbuf();
        if (!cb) return false;
        NVNcommandBuffer* c = cb->obj.get();
        const uint64_t skipped = gpu::compute_memo_skipped();
        api.nvnCommandBufferBeginRecording(c);
        api.nvnCommandBufferSetTexturePool(c, app.tex_pool.get());
        api.nvnCommandBufferSetSamplerPool(c, app.smp_pool.get());
        if (before) before(c);
        for (int step = 0; step < 2; ++step) {
            api.nvnCommandBufferBindProgram(c, (step ? second : first).get(), NVN_SHADER_STAGE_COMPUTE_BIT);
            api.nvnCommandBufferBarrier(c, NVN_BARRIER_ORDER_PRIMITIVES_BIT | NVN_BARRIER_INVALIDATE_TEXTURE_BIT);
            api.nvnCommandBufferBindUniformBuffer(c, NVN_SHADER_STAGE_COMPUTE, 0, (step ? b : a).address, 256);
            if (!step) api.nvnCommandBufferBindTexture(c, NVN_SHADER_STAGE_COMPUTE, 0, app.texture_handle(5, smp));
            else api.nvnCommandBufferBindImage(c, NVN_SHADER_STAGE_COMPUTE, 0, api.nvnDeviceGetImageHandle(app.device.get(), from));
            api.nvnCommandBufferBindImage(c, NVN_SHADER_STAGE_COMPUTE, step, api.nvnDeviceGetImageHandle(app.device.get(), 7 + step));
            api.nvnCommandBufferDispatchCompute(c, 2u >> step, 2u >> step, 1);
        }
        api.nvnCommandBufferBarrier(c, NVN_BARRIER_ORDER_PRIMITIVES_BIT | NVN_BARRIER_INVALIDATE_TEXTURE_BIT);
        api.nvnCommandBufferCopyTextureToBuffer(c, made->obj.get(), &level[0], &whole, out0.address, 0);
        api.nvnCommandBufferCopyTextureToBuffer(c, made->obj.get(), &level[1], &half, out1.address, 0);
        app.end_and_submit(*cb);
        app.finish();
        const uint64_t did = gpu::compute_memo_skipped() - skipped;
        std::printf("    %s: skipped %llu, level 0 is %d, level 1 is %d\n", what, static_cast<unsigned long long>(did), out0.ptr[0], out1.ptr[0]);
        bool good = did == skips || skips == kAny;
        for (int i = 0; i < 64; ++i) good = good && std::abs(out0.ptr[i * 4] - l0) <= 1 && (i >= 16 || std::abs(out1.ptr[i * 4] - l1) <= 1);
        if (!good) std::printf("      want: skipped %lld, %d, %d\n", static_cast<long long>(skips), l0, l1);
        return good;
    };
    const auto paint_into = [&](nvnapp::Tex& t, int l, int v) {
        std::memset(paint.ptr, v, 256);
        return [&, l](NVNcommandBuffer* c) {
            api.nvnCommandBufferCopyBufferToTexture(c, paint.address, t.obj.get(), l < 0 ? nullptr : &level[l], l == 1 ? &half : &whole, NVN_COPY_FLAGS_NONE);
        };
    };
    CHECK(frame("first", 0, 30, 70));
    CHECK(frame("second", kAny, 30, 70));
    CHECK(frame("again", 2, 30, 70));
    put(b, 50);
    CHECK(frame("other numbers in the second step", 1, 30, 80));
    CHECK(frame("again", 2, 30, 80));
    put(a, 30);
    CHECK(frame("other numbers in the first step", 0, 40, 90));
    CHECK(frame("again", 2, 40, 90));
    CHECK(frame("another texture", 0, 50, 100, paint_into(*base, -1, 20)));
    CHECK(frame("again", 2, 50, 100));
    CHECK(frame("a copy into the level that is read", 0, 50, 100, paint_into(*made, 0, 200)));
    CHECK(frame("again", 2, 50, 100));
    CHECK(frame("a copy into the level that is written", kAny, 50, 100, paint_into(*made, 1, 200)));
    CHECK(frame("the frame after", kAny, 50, 100));
    CHECK(frame("again", 2, 50, 100));
    from = 8;                                    // now it adds 50 to its own level, frame after frame
    CHECK(frame("reads what it writes", kAny, 50, 150));
    CHECK(frame("reads what it writes, again", kAny, 50, 200));
    CHECK(frame("reads what it writes, once more", kAny, 50, 250));
    from = 7;
    CHECK(frame("reads level 0 as before", kAny, 50, 100));
    CHECK(frame("the frame after", kAny, 50, 100));
    CHECK(frame("again", 2, 50, 100));
    CHECK_EQ(app.validation().errors, 0ull);
}

// base + a -> level 0 of an image, level 0 + b -> its level 1, level 0 + c -> another image. The second step is not recorded in two frames of three, as if
// its pipeline were not there: then nothing is known of level 1, but level 0 is as new as before, and the third step must see that it changed.
// A fourth step reads level 1, only in the first frame after each that made it. So it always finds one that is not recorded, with other contents each time.
NXTEST(a_step_that_is_not_recorded_hides_no_change) {
    REQUIRE(cache_ready());
    App app;
    App::Opts o;
    o.width = kW;
    o.height = kH;
    REQUIRE_WHY(app.init(o), app.error.c_str());
    auto& api = app.api;
    App::ShaderBlob cs = blob(add_cs_block(), "compute"), cs_sometimes = blob(add_sometimes_cs_block(), "compute"), cs_read = blob(add_read_cs_block(), "compute");
    auto always = app.make_program({&cs}), sometimes = app.make_program({&cs_sometimes}), reads = app.make_program({&cs_read});
    REQUIRE(always != nullptr && sometimes != nullptr && reads != nullptr);
    auto base = app.make_texture_2d(NVN_FORMAT_RGBA8, 8, 8, 0, 1, false), made = app.make_texture_2d(NVN_FORMAT_RGBA8, 8, 8, NVN_TEXTURE_FLAGS_IMAGE, 2, false),
         last = app.make_texture_2d(NVN_FORMAT_RGBA8, 8, 8, NVN_TEXTURE_FLAGS_IMAGE, 1, false), after = app.make_texture_2d(NVN_FORMAT_RGBA8, 4, 4, NVN_TEXTURE_FLAGS_IMAGE, 1, false);
    REQUIRE(base && made && last && after);
    fill(*base, 10, 10, 10);
    NVNtextureView level[2];
    for (int l = 0; l < 2; ++l) {
        api.nvnTextureViewSetDefaults(&level[l]);
        api.nvnTextureViewSetLevels(&level[l], l, 1);
        api.nvnTexturePoolRegisterImage(app.tex_pool.get(), 7 + l, made->obj.get(), &level[l]);
    }
    api.nvnTexturePoolRegisterImage(app.tex_pool.get(), 9, last->obj.get(), &level[0]);
    api.nvnTexturePoolRegisterImage(app.tex_pool.get(), 10, after->obj.get(), &level[0]);
    api.nvnTexturePoolRegisterTexture(app.tex_pool.get(), 11, made->obj.get(), &level[1]);
    api.nvnTexturePoolRegisterTexture(app.tex_pool.get(), 5, base->obj.get(), nullptr);
    api.nvnTexturePoolRegisterTexture(app.tex_pool.get(), 6, made->obj.get(), &level[0]);
    const int smp = app.make_nearest_sampler();
    const App::Buf add[4] = {app.make_buffer(256), app.make_buffer(256), app.make_buffer(256), app.make_buffer(256)},
                   out[4] = {app.make_buffer(256), app.make_buffer(256), app.make_buffer(256), app.make_buffer(256)};
    const NVNcopyRegion whole = {0, 0, 0, 8, 8, 1}, half = {0, 0, 0, 4, 4, 1};
    const uint64_t presents = gpu::counters().presents;
    for (const bool by_image : {false, true}) {  // how the third step reads level 0: as a texture, as a storage image
        int not_recorded = 0, in_a_row = 0, most = 0, looked = 0;
        for (int f = 0; f < 9; ++f) {
            gpu::counters().presents.fetch_add(1);
            const int value[4] = {20 + 10 * f, 40 + 3 * f, by_image ? 7 : 5, 9};
            const bool look = f && !in_a_row;
            for (int i = 0; i < 4; ++i) {
                const float v = static_cast<float>(value[i]) / 255.0f, four[4] = {v, v, v, 0.0f};
                std::memcpy(add[i].ptr, four, sizeof four);
            }
            auto cb = app.make_cmdbuf();
            REQUIRE(cb != nullptr);
            NVNcommandBuffer* c = cb->obj.get();
            api.nvnCommandBufferBeginRecording(c);
            api.nvnCommandBufferSetTexturePool(c, app.tex_pool.get());
            api.nvnCommandBufferSetSamplerPool(c, app.smp_pool.get());
            for (int step = 0; step < 3 + look; ++step) {
                const bool image = step == 2 && by_image, small = step == 1 || step == 3;
                api.nvnCommandBufferBindProgram(c, (image ? reads : step == 1 ? sometimes : always).get(), NVN_SHADER_STAGE_COMPUTE_BIT);
                api.nvnCommandBufferBarrier(c, NVN_BARRIER_ORDER_PRIMITIVES_BIT | NVN_BARRIER_INVALIDATE_TEXTURE_BIT);
                api.nvnCommandBufferBindUniformBuffer(c, NVN_SHADER_STAGE_COMPUTE, 0, add[step].address, 256);
                if (image) api.nvnCommandBufferBindImage(c, NVN_SHADER_STAGE_COMPUTE, 0, api.nvnDeviceGetImageHandle(app.device.get(), 7));
                else api.nvnCommandBufferBindTexture(c, NVN_SHADER_STAGE_COMPUTE, 0, app.texture_handle(step == 3 ? 11 : step ? 6 : 5, smp));
                api.nvnCommandBufferBindImage(c, NVN_SHADER_STAGE_COMPUTE, image, api.nvnDeviceGetImageHandle(app.device.get(), 7 + step));
                api.nvnCommandBufferDispatchCompute(c, small ? 1 : 2, small ? 1 : 2, 1);
            }
            api.nvnCommandBufferBarrier(c, NVN_BARRIER_ORDER_PRIMITIVES_BIT | NVN_BARRIER_INVALIDATE_TEXTURE_BIT);
            api.nvnCommandBufferCopyTextureToBuffer(c, made->obj.get(), &level[0], &whole, out[0].address, 0);
            api.nvnCommandBufferCopyTextureToBuffer(c, made->obj.get(), &level[1], &half, out[1].address, 0);
            api.nvnCommandBufferCopyTextureToBuffer(c, last->obj.get(), nullptr, &whole, out[2].address, 0);
            if (look) api.nvnCommandBufferCopyTextureToBuffer(c, after->obj.get(), nullptr, &half, out[3].address, 0);
            app.end_and_submit(*cb);
            app.finish();
            const int level0 = 10 + value[0];
            const bool made_it = std::abs(out[1].ptr[0] - (level0 + value[1])) <= 1;
            in_a_row = made_it ? 0 : in_a_row + 1;
            most = std::max(most, in_a_row);
            not_recorded += !made_it;
            std::printf("    frame %d: level 0 is %d, level 1 is %s, the other image is %d\n", f, out[0].ptr[0], made_it ? "new" : "old", out[2].ptr[0]);
            for (int i = 0; i < 64; ++i) {
                CHECK(std::abs(out[0].ptr[i * 4] - level0) <= 1);
                CHECK(std::abs(out[2].ptr[i * 4] - (level0 + value[2])) <= 1);
                CHECK(!look || i >= 16 || std::abs(out[3].ptr[i * 4] - (out[1].ptr[0] + value[3])) <= 1);
            }
            looked += look && !made_it;
        }
        CHECK(not_recorded >= 4 && most == 2 && looked >= 2);   // else this shows nothing
    }
    // [nvn] gpl_async, as above: a submission has to see the old count before the wait
    gpu::counters().presents = presents;
    auto cb = app.make_cmdbuf();
    REQUIRE(cb != nullptr);
    api.nvnCommandBufferBeginRecording(cb->obj.get());
    api.nvnCommandBufferCopyTextureToBuffer(cb->obj.get(), last->obj.get(), nullptr, &whole, out[2].address, 0);
    app.end_and_submit(*cb);
    app.finish();
    while (gpu::gpl_frames_flowing()) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK_EQ(app.validation().errors, 0ull);
}

// [nvn] compute_memo_check: a step that would be skipped runs and is found to make what was there, or something else.
NXTEST(skipped_steps_can_be_checked) {
    REQUIRE(cache_ready());
    App app;
    App::Opts o;
    o.width = kW;
    o.height = kH;
    REQUIRE_WHY(app.init(o), app.error.c_str());
    auto& api = app.api;
    App::ShaderBlob cs = blob(add_cs_block(), "compute");
    auto prog = app.make_program({&cs});
    auto base = app.make_texture_2d(NVN_FORMAT_RGBA8, 8, 8, 0, 1, false), made = app.make_texture_2d(NVN_FORMAT_RGBA8, 8, 8, NVN_TEXTURE_FLAGS_IMAGE, 1, false);
    REQUIRE(prog && base && made);
    fill(*base, 10, 10, 10);
    api.nvnTexturePoolRegisterTexture(app.tex_pool.get(), 5, base->obj.get(), nullptr);
    api.nvnTexturePoolRegisterImage(app.tex_pool.get(), 7, made->obj.get(), nullptr);
    const int smp = app.make_nearest_sampler();
    const App::Buf add = app.make_buffer(256), out = app.make_buffer(256);
    const float v = 20.0f / 255.0f, four[4] = {v, v, v, 0.0f};
    std::memcpy(add.ptr, four, sizeof four);
    const NVNcopyRegion whole = {0, 0, 0, 8, 8, 1};
    gpu::MemoCheck& check = gpu::g_memo_check;
    const gpu::MemoCheck was = check;
    const Refusals refusals;
    struct Step { uint32_t every; bool spoil; uint64_t skipped, looked, differed; bool refused = false; };
    constexpr uint64_t kAny = ~0ull;             // the first one brought both textures to the card, which counts as a write
    for (const Step& s : {Step{0, false, 0, 0, 0}, Step{0, false, kAny, 0, 0}, Step{0, false, 1, 0, 0}, Step{1, false, 0, 1, 0}, Step{1, true, 0, 1, 1}, Step{0, false, 1, 0, 0},
                          Step{1, false, 0, 0, 0, true}, Step{0, false, 0, 0, 0}, Step{0, false, 1, 0, 0}}) {   // refused by the queue: there is nothing to compare, and it is made again
        check.every = s.every;
        check.spoil = s.spoil;
        g_refuse = s.refused ? 2 : 0;
        const uint64_t skipped = gpu::compute_memo_skipped(), looked = check.looked, differed = check.differed, bytes = check.bytes, not_zero = check.not_zero;
        auto cb = app.make_cmdbuf();
        REQUIRE(cb != nullptr);
        NVNcommandBuffer* c = cb->obj.get();
        api.nvnCommandBufferBeginRecording(c);
        api.nvnCommandBufferSetTexturePool(c, app.tex_pool.get());
        api.nvnCommandBufferSetSamplerPool(c, app.smp_pool.get());
        api.nvnCommandBufferBindProgram(c, prog.get(), NVN_SHADER_STAGE_COMPUTE_BIT);
        api.nvnCommandBufferBindUniformBuffer(c, NVN_SHADER_STAGE_COMPUTE, 0, add.address, 256);
        api.nvnCommandBufferBindTexture(c, NVN_SHADER_STAGE_COMPUTE, 0, app.texture_handle(5, smp));
        api.nvnCommandBufferBindImage(c, NVN_SHADER_STAGE_COMPUTE, 0, api.nvnDeviceGetImageHandle(app.device.get(), 7));
        api.nvnCommandBufferDispatchCompute(c, 2, 2, 1);
        api.nvnCommandBufferBarrier(c, NVN_BARRIER_ORDER_PRIMITIVES_BIT | NVN_BARRIER_INVALIDATE_TEXTURE_BIT);
        api.nvnCommandBufferCopyTextureToBuffer(c, made->obj.get(), nullptr, &whole, out.address, 0);
        app.end_and_submit(*cb);
        app.finish();
        CHECK(s.skipped == kAny || gpu::compute_memo_skipped() - skipped == s.skipped);
        CHECK_EQ(check.looked - looked, s.looked);
        CHECK_EQ(check.differed - differed, s.differed);
        CHECK_EQ(check.bytes - bytes, s.looked * 256);
        CHECK(check.not_zero - not_zero >= s.looked * 192);   // it did compare a picture
        for (int i = 0; i < 64; ++i) CHECK(std::abs(out.ptr[i * 4] - 30) <= 1);
    }
    check.every = was.every;
    check.spoil = was.spoil;
    CHECK_EQ(app.validation().errors, 0ull);
}

NXTEST(pool_arrays_sample_by_handle) {
    REQUIRE(cache_ready());
    // For the watched texture below. It has a fixed address: before the device, whose driver could put something there.
    constexpr size_t bytes = 1 << 20;
    struct Heap {
        bool ok = nxrt::mem::init() && nxrt::mem::heap_create(64ull << 20) && nxrt::mem::heap_commit(0, bytes);
        ~Heap() { nxrt::mem::shutdown(); }
    } heap;
    REQUIRE(heap.ok);
    App app;
    App::Opts o;
    o.width = kW;
    o.height = kH;
    REQUIRE_WHY(app.init(o), app.error.c_str());
    // From the start, as the first texture that is streamed starts it otherwise, and it must end before the memory does.
    struct Watch {
        App& app;
        bool on = nxrt::config_get_bool("nvn", "tex_write_watch", true);
        ~Watch() {
            if (!on) return;
            app.finish();
            gpu::run_on_render_thread([] { gpu::tex_watch_heap_for_test(false); });
        }
    } watch{app};
    if (watch.on) gpu::run_on_render_thread([] { CHECK(gpu::tex_watch_heap_for_test(true)); });
    App::ShaderBlob vs = blob(vs_block(), "vertex"), fs = blob(pool_fs_block(), "fragment");
    auto prog = app.make_program({&vs, &fs});
    REQUIRE(prog != nullptr);
    auto& api = app.api;
    // 2D textures at ids 5 (red) and 9 (green), a cube at 12 (32, 0, 0), all filled before their first use
    auto red = app.make_texture_2d(NVN_FORMAT_RGBA8, 4, 4, 0, 1, false), green = app.make_texture_2d(NVN_FORMAT_RGBA8, 4, 4, 0, 1, false),
         blue = app.make_texture_2d(NVN_FORMAT_RGBA8, 4, 4, 0, 1, false);
    auto cube = make_cube(app);
    REQUIRE(red && green && blue && cube);
    fill(*red, 255, 0, 0);
    fill(*green, 0, 255, 0);
    fill(*blue, 0, 0, 255);
    fill(*cube, 32, 0, 0);
    api.nvnTexturePoolRegisterTexture(app.tex_pool.get(), 5, red->obj.get(), nullptr);
    api.nvnTexturePoolRegisterTexture(app.tex_pool.get(), 9, green->obj.get(), nullptr);
    api.nvnTexturePoolRegisterTexture(app.tex_pool.get(), 12, cube->obj.get(), nullptr);
    const int smp = app.make_nearest_sampler();
    const App::Buf ub = app.make_buffer(256);
    uint32_t* handles = reinterpret_cast<uint32_t*>(ub.ptr);
    auto rt = app.make_texture_2d(NVN_FORMAT_RGBA8, kW, kH, 0, 1, false);
    REQUIRE(rt != nullptr);
    const App::Buf out = app.make_buffer(static_cast<size_t>(kW) * kH * 4);
    auto frame = [&](uint32_t h2d, uint32_t hcube) {
        handles[0] = h2d;
        handles[1] = hcube;
        return render(app, prog.get(), *rt, out, [&](NVNcommandBuffer* c) {
            api.nvnCommandBufferSetTexturePool(c, app.tex_pool.get());
            api.nvnCommandBufferSetSamplerPool(c, app.smp_pool.get());
            api.nvnCommandBufferBindUniformBuffer(c, NVN_SHADER_STAGE_FRAGMENT, 0, ub.address, 256);
        });
    };
    const auto s0 = nxrt::nvn::backend_stats();
    const uint32_t h5 = static_cast<uint32_t>(app.texture_handle(5, smp)), h9 = static_cast<uint32_t>(app.texture_handle(9, smp)),
                   h12 = static_cast<uint32_t>(app.texture_handle(12, smp));
    CHECK(all_pixels(frame(h9, h12), 32, 255, 0, 255, 1, "2D id 9 green + cube id 12"));
    CHECK(all_pixels(frame(h5, h12), 255, 0, 0, 255, 1, "2D id 5 red + cube id 12"));
    // id 9 registered again: the next draw samples the new texture (only that id is written)
    api.nvnTexturePoolRegisterTexture(app.tex_pool.get(), 9, blue->obj.get(), nullptr);
    CHECK(all_pixels(frame(h9, h12), 32, 0, 255, 255, 1, "id 9 now blue + cube id 12"));
    // A cube as 2D reads its first face; a 2D texture as cube gets the dummy.
    CHECK(all_pixels(frame(h12, h9), 32, 0, 0, -1, 1, "cube first face as 2D, flat texture as cube dummy"));
    // finalized while still registered at id 5, no live texture on its storage: the dummy, not the released image
    api.nvnTextureFinalize(red->obj.get());
    CHECK(all_pixels(frame(h5, h12), 32, 0, 0, -1, 1, "id 5 finalized + cube id 12"));
    // A float-backed probe registered through an explicit integer view must still be a float
    // image in the pool: the translated TEX returns register bits through OpTypeFloat.
    auto probe = make_cube(app, NVN_FORMAT_RGBA32F);
    REQUIRE(probe != nullptr);
    NVNcopyRegion region = {0, 0, 0, 4, 4, 6};
    std::vector<float> texels(4 * 4 * 6 * 4, 0.0f);
    for (size_t i = 0; i < texels.size(); i += 4) { texels[i] = 0.5f; texels[i + 3] = 1.0f; }
    api.nvnTextureWriteTexels(probe->obj.get(), nullptr, &region, texels.data());
    NVNtextureView view;
    api.nvnTextureViewSetDefaults(&view);
    api.nvnTextureViewSetFormat(&view, NVN_FORMAT_RGBA32UI);
    api.nvnTexturePoolRegisterTexture(app.tex_pool.get(), 12, probe->obj.get(), &view);
    CHECK(all_pixels(frame(h5, h12), 128, 0, 0, -1, 1, "float probe via explicit integer view"));
    auto integer_probe = make_cube(app, NVN_FORMAT_RGBA32UI);
    REQUIRE(integer_probe != nullptr);
    api.nvnTextureWriteTexels(integer_probe->obj.get(), nullptr, &region, texels.data());
    api.nvnTexturePoolRegisterTexture(app.tex_pool.get(), 12, integer_probe->obj.get(), nullptr);
    CHECK(all_pixels(frame(h5, h12), 128, 0, 0, -1, 1, "integer probe holding float register bits"));
    api.nvnTextureViewSetFormat(&view, NVN_FORMAT_RGBA32F);
    api.nvnTexturePoolRegisterTexture(app.tex_pool.get(), 12, integer_probe->obj.get(), &view);
    CHECK(all_pixels(frame(h5, h12), 128, 0, 0, -1, 1, "integer probe via explicit float view"));
    const auto s1 = nxrt::nvn::backend_stats();
    CHECK_EQ(s1.draws - s0.draws, 8ull);
    CHECK_EQ(s1.draws_skipped - s0.draws_skipped, 0ull);
    // The pool watch list must revisit a streamed image even after it reached the sampled layout and stopped reporting writes.
    auto moving = app.make_texture_2d(NVN_FORMAT_RGBA8, 256, 256, 0, 1, false);
    REQUIRE(moving);
    api.nvnTexturePoolRegisterTexture(app.tex_pool.get(), 9, moving->obj.get(), nullptr);
    api.nvnTexturePoolRegisterTexture(app.tex_pool.get(), 12, cube->obj.get(), nullptr);
    const bool stream = nxrt::config_get_bool("nvn", "tex_stream", true) && nxrt::config_get_bool("nvn", "gpu_untile", true);
    for (int i = 0; i < 14; ++i) {
        gpu::counters().presents.fetch_add(1);
        const uint8_t value = static_cast<uint8_t>(i * 16);
        fill(*moving, 0, value, 0);
        if (i < 10 || !stream) api.nvnMemoryPoolFlushMappedRange(moving->pool->obj.get(), static_cast<ptrdiff_t>(moving->offset), moving->size);
        CHECK(all_pixels(frame(h9, h12), 32, value, 0, 255, 1, "streamed pool image"));
    }
    if (stream) {
        auto* t = host_of<Texture>(moving->obj.get());
        REQUIRE(t);
        gpu::counters().presents.fetch_add(300);
        fill(*moving, 0, 72, 0);
        CHECK(all_pixels(frame(h9, h12), 32, 72, 0, 255, 1, "last streamed write"));
        // This pool is outside the watchable heap. Even if the pixels stand still for an interval, keep reading.
        gpu::counters().presents.fetch_add(300);
        CHECK(all_pixels(frame(h9, h12), 32, 72, 0, 255, 1, "unchanged pool image"));
        gpu::counters().presents.fetch_add(1);
        fill(*moving, 0, 88, 0);
        CHECK(all_pixels(frame(h9, h12), 32, 88, 0, 255, 1, "unwatchable pool image"));
    }
    if (stream && watch.on) {
        nvnapp::Pool pool;
        pool.obj = std::make_unique<NVNmemoryPool>();
        pool.mem.view = reinterpret_cast<uint8_t*>(nxrt::mem::kHeapBase);
        pool.mem.size = bytes;
        NVNmemoryPoolBuilder builder;
        api.nvnMemoryPoolBuilderSetDevice(&builder, app.device.get());
        api.nvnMemoryPoolBuilderSetDefaults(&builder);
        api.nvnMemoryPoolBuilderSetStorage(&builder, pool.base(), bytes);
        api.nvnMemoryPoolBuilderSetFlags(&builder, NVN_MEMORY_POOL_FLAGS_CPU_UNCACHED | NVN_MEMORY_POOL_FLAGS_GPU_CACHED);
        REQUIRE(api.nvnMemoryPoolInitialize(pool.obj.get(), &builder));
        struct Finish {
            App& app;
            nvnapp::Pool& pool;
            ~Finish() {
                app.finish();
                app.api.nvnMemoryPoolFinalize(pool.obj.get());
            }
        } finish{app, pool};
        const uint64_t address = api.nvnMemoryPoolGetBufferAddress(pool.obj.get());
        gpu::run_on_render_thread([&] { CHECK(gpu::resolve_buffer(address, bytes).ok); });
        auto watched = app.make_texture_2d(NVN_FORMAT_RGBA8, 256, 256, 0, 1, false, &pool);
        REQUIRE(watched);
        auto* image = host_of<Texture>(watched->obj.get());
        REQUIRE(image);
        api.nvnTexturePoolRegisterTexture(app.tex_pool.get(), 9, watched->obj.get(), nullptr);
        const auto sample = [&](int value, uint32_t presents = 1) {
            gpu::counters().presents.fetch_add(presents);
            CHECK(all_pixels(frame(h9, h12), 32, value, 0, 255, 1, "watched texture"));
        };
        const auto write = [&](int value) { fill(*watched, 0, static_cast<uint8_t>(value), 0); };
        for (int i = 1; i <= 12; ++i) { write(i); sample(i); }
        gpu::run_frame_sync([&](gpu::Frame& f) {
            gpu::tex_poll_cpu_writes();
            gpu::tex_transition(image, f, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
            const VkClearColorValue green = {{0, 1, 0, 1}};
            const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdClearColorImage(f.cb, gpu::tex_image(image), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &green, 1, &range);
            gpu::tex_mark_gpu_written(image);
            gpu::tex_transition(image, f, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        });
        sample(255);
        write(112); sample(112);
        write(128); sample(128);
        for (int i = 1; i <= 12; ++i) { write(i); sample(i); }
        // Changing storage stays in streaming, even though arming the watch would work.
        write(144); sample(144, 300);
        const auto active = gpu::tex_write_gen(image);
        sample(144);
        CHECK_EQ(gpu::tex_write_gen(image), active + 1);
        {
            nxrt::mem::ww::OsWriteScope busy(watched->memory(), watched->size);
            sample(144, 300);
        }
        write(160); sample(160);     // the refused arm cannot leave this write unseen
        sample(160, 300);
        sample(160, 300);             // stable and watchable again
        const auto stopped = gpu::tex_write_gen(image);
        sample(160);
        CHECK_EQ(gpu::tex_write_gen(image), stopped);
        write(176); sample(176);
        api.nvnTextureFinalize(watched->obj.get());
    }
    CHECK_EQ(app.validation().errors, 0ull);
}

namespace {
PFN_vkEndCommandBuffer g_end;
PFN_vkCmdCopyImageToBuffer g_copy;
std::atomic<VkCommandBuffer> g_picture{VK_NULL_HANDLE};     // the commands that copy the picture out
}  // namespace

// A texture that dropped commands were the first to fill waits for its turn again. Until then a draw through the pool reads the dummy, and not an image
// that nothing was put into, though the pool's descriptors had its view already. One that had content before them is drawn with that.
NXTEST(pool_arrays_do_not_read_what_a_dropped_submission_was_to_fill) {
    REQUIRE(cache_ready());
    App app;
    App::Opts o;
    o.width = kW;
    o.height = kH;
    REQUIRE_WHY(app.init(o), app.error.c_str());
    if (!app.dev->features().bc) {
        nxtest::skip("needs BC");
        return;
    }
    App::ShaderBlob vs = blob(vs_block(), "vertex"), fs = blob(pool_fs_block(), "fragment");
    auto prog = app.make_program({&vs, &fs});
    auto cube = make_cube(app);
    auto rt = app.make_texture_2d(NVN_FORMAT_RGBA8, kW, kH, 0, 1, false);
    REQUIRE(prog && cube && rt);
    auto& api = app.api;
    fill(*cube, 32, 0, 0);
    api.nvnTexturePoolRegisterTexture(app.tex_pool.get(), 12, cube->obj.get(), nullptr);
    const int smp = app.make_nearest_sampler();
    const App::Buf ub = app.make_buffer(256);
    uint32_t* handles = reinterpret_cast<uint32_t*>(ub.ptr);
    const App::Buf out = app.make_buffer(static_cast<size_t>(kW) * kH * 4);
    const auto frame = [&](int id) {                     // the texture there plus the cube's (32, 0, 0)
        handles[0] = static_cast<uint32_t>(app.texture_handle(id, smp));
        handles[1] = static_cast<uint32_t>(app.texture_handle(12, smp));
        return render(app, prog.get(), *rt, out, [&](NVNcommandBuffer* c) {
            api.nvnCommandBufferSetTexturePool(c, app.tex_pool.get());
            api.nvnCommandBufferSetSamplerPool(c, app.smp_pool.get());
            api.nvnCommandBufferBindUniformBuffer(c, NVN_SHADER_STAGE_FRAGMENT, 0, ub.address, 256);
        });
    };
    const auto dropped = [&](int id) {
        g_picture = VK_NULL_HANDLE;
        g_copy = std::exchange(vkCmdCopyImageToBuffer, [](VkCommandBuffer cb, VkImage i, VkImageLayout l, VkBuffer b, uint32_t n, const VkBufferImageCopy* r) {
            g_picture = cb;
            g_copy(cb, i, l, b, n, r);
        });
        g_end = std::exchange(vkEndCommandBuffer, [](VkCommandBuffer cb) -> VkResult {
            const VkResult r = g_end(cb);                // so that validation knows it as ended
            VkCommandBuffer picture = cb;
            return g_picture.compare_exchange_strong(picture, VK_NULL_HANDLE) ? VK_ERROR_OUT_OF_HOST_MEMORY : r;   // once
        });
        frame(id);
        vkEndCommandBuffer = g_end;
        vkCmdCopyImageToBuffer = g_copy;
    };
    const auto colour = [&](const nvnapp::Tex& t, uint16_t rgb565) {
        const uint8_t block[8] = {static_cast<uint8_t>(rgb565), static_cast<uint8_t>(rgb565 >> 8)};
        for (size_t i = 0; i + 8 <= t.size; i += 8) std::memcpy(t.memory() + i, block, 8);
        api.nvnMemoryPoolFlushMappedRange(t.pool->obj.get(), static_cast<ptrdiff_t>(t.offset), t.size);
    };
    const auto next_present = [] { gpu::counters().presents.fetch_add(1); };
    const auto time_used_up = [] { gpu::run_on_render_thread(gpu::own_spend_uploads_for_test); };
    for (int i = 0; i < 500 && frame(7)[0] != 32; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));   // the first pipeline may still be made
    CHECK(all_pixels(frame(7), 32, 0, 0, -1, 1, "nothing there: the dummy"));
    // White images whose memory the next one is likely to get.
    for (int i = 0; i < 6; ++i) {
        auto white = app.make_texture_2d(NVN_FORMAT_RGB_DXT1, 256, 256, 0, 1, false);
        REQUIRE(white);
        colour(*white, 0xffff);
        api.nvnTexturePoolRegisterTexture(app.tex_pool.get(), 5, white->obj.get(), nullptr);
        next_present();
        CHECK(all_pixels(frame(5), 255, 255, 255, -1, 1, "white"));
        api.nvnTextureFinalize(white->obj.get());
    }
    for (int i = 0; i < 3; ++i) frame(7);                // nothing is there
    auto tex = app.make_texture_2d(NVN_FORMAT_RGB_DXT1, 256, 256, 0, 1, false);
    REQUIRE(tex);
    Texture* tex_t = host_of<Texture>(tex->obj.get());
    const Texture* t = tex_t;
    colour(*tex, 0x07e0);
    api.nvnTexturePoolRegisterTexture(app.tex_pool.get(), 9, tex->obj.get(), nullptr);
    const auto rewritten = [&] {                         // the ids that the pools' descriptors are written again for, so far
        uint64_t n = 0;
        gpu::run_on_render_thread([&] { n = host_of<TexturePool>(app.tex_pool.get())->version; });
        return n;
    };
    next_present();
    uint64_t before = rewritten();
    dropped(9);
    CHECK(gpu::tex_wants_refill(t));
    CHECK_EQ(rewritten() - before, 1ull);                // an image over zeroed memory would look like the dummy
    time_used_up();
    CHECK(all_pixels(frame(9), 32, 0, 0, -1, 1, "waits for its turn: the dummy"));
    CHECK(gpu::tex_wants_refill(t));
    next_present();
    CHECK(all_pixels(frame(9), 32, 255, 0, -1, 1, "filled again"));
    colour(*tex, 0xffff);
    before = rewritten();
    for (const char* what : {"waits with what it had", "and after a second drop"}) {
        next_present();
        const uint64_t filled = gpu::tex_write_gen(tex_t);
        dropped(9);
        CHECK(gpu::tex_wants_refill(t) && gpu::tex_write_gen(tex_t) > filled);   // the commands that filled it were among them
        CHECK_EQ(rewritten(), before);
        time_used_up();
        CHECK(all_pixels(frame(9), 32, 255, 0, -1, 1, what));
    }
    next_present();
    CHECK(all_pixels(frame(9), 255, 255, 255, -1, 1, "has the new content"));
    app.finish();
    CHECK_EQ(app.validation().errors, 0ull);
}

namespace {
PFN_vkEndCommandBuffer g_whole_end;
PFN_vkCmdCopyImageToBuffer g_whole_copy;
std::atomic<VkCommandBuffer> g_whole_picture{VK_NULL_HANDLE};   // the commands that copy the picture out
}  // namespace

// A render target that dropped commands moved to its sampled layout is not in that layout. The pool had seen it ready in them and must look at it
// again, or the next draw samples it as the attachment it still is.
NXTEST(pool_arrays_move_a_target_again_after_a_dropped_submission) {
    REQUIRE(cache_ready());
    App app;
    App::Opts o;
    o.width = kW;
    o.height = kH;
    REQUIRE_WHY(app.init(o), app.error.c_str());
    App::ShaderBlob vs = blob(vs_block(), "vertex"), fs = blob(pool_fs_block(), "fragment");
    auto prog = app.make_program({&vs, &fs});
    auto cube = make_cube(app);
    auto rt = app.make_texture_2d(NVN_FORMAT_RGBA8, kW, kH, 0, 1, false);
    auto target = app.make_texture_2d(NVN_FORMAT_RGBA8, kW, kH, 0, 1, false);
    REQUIRE(prog && cube && rt && target);
    auto& api = app.api;
    fill(*cube, 32, 0, 0);
    api.nvnTexturePoolRegisterTexture(app.tex_pool.get(), 12, cube->obj.get(), nullptr);
    api.nvnTexturePoolRegisterTexture(app.tex_pool.get(), 9, target->obj.get(), nullptr);
    Texture* t = host_of<Texture>(target->obj.get());
    const int smp = app.make_nearest_sampler();
    const App::Buf ub = app.make_buffer(256);
    uint32_t* handles = reinterpret_cast<uint32_t*>(ub.ptr);
    handles[0] = static_cast<uint32_t>(app.texture_handle(9, smp));
    handles[1] = static_cast<uint32_t>(app.texture_handle(12, smp));
    const App::Buf out = app.make_buffer(static_cast<size_t>(kW) * kH * 4);
    const auto frame = [&] {                             // the target plus the cube's (32, 0, 0), drawn twice: the pool sees at the second draw what the first moved
        return render(app, prog.get(), *rt, out, [&](NVNcommandBuffer* c) {
            api.nvnCommandBufferSetTexturePool(c, app.tex_pool.get());
            api.nvnCommandBufferSetSamplerPool(c, app.smp_pool.get());
            api.nvnCommandBufferBindUniformBuffer(c, NVN_SHADER_STAGE_FRAGMENT, 0, ub.address, 256);
            api.nvnCommandBufferDrawArrays(c, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3);
        });
    };
    const auto clear = [&](float g, float b) {
        auto cb = app.make_cmdbuf();
        REQUIRE(cb != nullptr);
        NVNcommandBuffer* c = cb->obj.get();
        NVNtexture* to = target->obj.get();
        const float colour[4] = {0.0f, g, b, 1.0f};
        api.nvnCommandBufferBeginRecording(c);
        api.nvnCommandBufferSetRenderTargets(c, 1, &to, nullptr, nullptr, nullptr);
        api.nvnCommandBufferSetScissor(c, 0, 0, kW, kH);
        api.nvnCommandBufferClearColor(c, 0, colour, NVN_CLEAR_COLOR_MASK_RGBA);
        app.end_and_submit(*cb);
        app.finish();
    };
    clear(1, 0);
    for (int i = 0; i < 500 && frame()[0] != 32; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));   // the first pipeline may still be made
    CHECK(all_pixels(frame(), 32, 255, 0, -1, 1, "the target, green"));
    const VkImageLayout sampled = gpu::tex_sampled_layout(t);
    CHECK_EQ(static_cast<int>(gpu::tex_layout(t)), static_cast<int>(sampled));
    clear(0, 1);
    const VkImageLayout drawn = gpu::tex_layout(t);
    CHECK(drawn != sampled);
    g_whole_picture = VK_NULL_HANDLE;
    g_whole_copy = std::exchange(vkCmdCopyImageToBuffer,
                                 [](VkCommandBuffer cb, VkImage i, VkImageLayout l, VkBuffer b, uint32_t n, const VkBufferImageCopy* r) {
                                     g_whole_picture = cb;
                                     g_whole_copy(cb, i, l, b, n, r);
                                 });
    g_whole_end = std::exchange(vkEndCommandBuffer, [](VkCommandBuffer cb) -> VkResult {
        const VkResult r = g_whole_end(cb);              // so that validation knows it as ended
        VkCommandBuffer picture = cb;
        return g_whole_picture.compare_exchange_strong(picture, VK_NULL_HANDLE) ? VK_ERROR_OUT_OF_HOST_MEMORY : r;   // once
    });
    frame();
    vkEndCommandBuffer = g_whole_end;
    vkCmdCopyImageToBuffer = g_whole_copy;
    CHECK_EQ(static_cast<int>(gpu::tex_layout(t)), static_cast<int>(drawn));      // the move never happened
    CHECK(all_pixels(frame(), 32, 0, 255, -1, 1, "the target, blue"));
    CHECK_EQ(static_cast<int>(gpu::tex_layout(t)), static_cast<int>(sampled));    // and is made for the draw that samples it
    app.finish();
    CHECK_EQ(app.validation().errors, 0ull);
}

// A texture finalized while still registered is drawn through the image of the live texture on its storage, and gives that image back with
// it (fefw-recomp #174, ported from their 83538ad: the game remade its 8192 x 8192 shadow maps over the same storage while the old ids stayed registered, each set of images
// outlived its textures, and video memory ran out until the device was lost).
NXTEST(pool_arrays_finalized_textures_give_back_a_live_alias_image) {
    REQUIRE(cache_ready());
    App app;
    App::Opts o;
    o.width = kW;
    o.height = kH;
    REQUIRE_WHY(app.init(o), app.error.c_str());
    App::ShaderBlob vs = blob(vs_block(), "vertex"), fs = blob(pool_fs_block(), "fragment");
    auto prog = app.make_program({&vs, &fs});
    REQUIRE(prog != nullptr);
    auto& api = app.api;
    auto cube = make_cube(app);
    auto rt = app.make_texture_2d(NVN_FORMAT_RGBA8, kW, kH, 0, 1, false);
    REQUIRE(cube && rt);
    fill(*cube, 32, 0, 0);
    api.nvnTexturePoolRegisterTexture(app.tex_pool.get(), 12, cube->obj.get(), nullptr);
    const int smp = app.make_nearest_sampler();
    const App::Buf ub = app.make_buffer(256);
    uint32_t* handles = reinterpret_cast<uint32_t*>(ub.ptr);
    const App::Buf out = app.make_buffer(static_cast<size_t>(kW) * kH * 4);
    // the 2D texture at `id` plus the cube's (32, 0, 0)
    auto frame = [&](int id) {
        handles[0] = static_cast<uint32_t>(app.texture_handle(id, smp));
        handles[1] = static_cast<uint32_t>(app.texture_handle(12, smp));
        return render(app, prog.get(), *rt, out, [&](NVNcommandBuffer* c) {
            api.nvnCommandBufferSetTexturePool(c, app.tex_pool.get());
            api.nvnCommandBufferSetSamplerPool(c, app.smp_pool.get());
            api.nvnCommandBufferBindUniformBuffer(c, NVN_SHADER_STAGE_FRAGMENT, 0, ub.address, 256);
        });
    };
    // Texture images alive once the releases queued so far have run (two later submissions destroy what they released).
    auto images = [&]() {
        frame(7);
        frame(7);
        int64_t n = -1;
        be::gpu::run_on_render_thread([&] {
            for (const auto& g : nxrt::gauge_read_all())
                if (g.first == "nvn.textures_live") n = g.second;
        });
        return n;
    };
    const int64_t base = images();   // nothing at id 7: the cube and the render target
    // One texture object after another over the same storage, each registered at an id of its own; the finalized ones stay registered.
    const size_t storage = app.pool_main->take(4096, 4096);
    auto make = [&](uint8_t green) {
        auto t = std::make_unique<nvnapp::Tex>();
        t->obj = std::make_unique<NVNtexture>();
        std::memset(t->obj.get(), 0, sizeof(NVNtexture));
        NVNtextureBuilder b;
        api.nvnTextureBuilderSetDevice(&b, app.device.get());
        api.nvnTextureBuilderSetDefaults(&b);
        api.nvnTextureBuilderSetTarget(&b, NVN_TEXTURE_TARGET_2D);
        api.nvnTextureBuilderSetSize2D(&b, 4, 4);
        api.nvnTextureBuilderSetFormat(&b, NVN_FORMAT_RGBA8);
        t->pool = app.pool_main.get();
        t->offset = storage;
        t->size = api.nvnTextureBuilderGetStorageSize(&b);
        api.nvnTextureBuilderSetStorage(&b, t->pool->obj.get(), static_cast<ptrdiff_t>(storage));
        if (t->size > 4096 || !api.nvnTextureInitialize(t->obj.get(), &b)) return std::unique_ptr<nvnapp::Tex>();
        fill(*t, 0, green, 0);
        return t;
    };
    constexpr int kSets = 4, kFirstId = 20;
    std::vector<std::unique_ptr<nvnapp::Tex>> sets;
    for (int i = 0; i < kSets; ++i) {
        if (i) api.nvnTextureFinalize(sets.back()->obj.get());
        const uint8_t green = static_cast<uint8_t>(50 * (i + 1));
        sets.push_back(make(green));
        REQUIRE(sets.back() != nullptr);
        api.nvnTexturePoolRegisterTexture(app.tex_pool.get(), kFirstId + i, sets.back()->obj.get(), nullptr);
        // the live texture's id, and every older one, which is sampled through the live texture's image
        for (int j = i; j >= 0; --j) CHECK(all_pixels(frame(kFirstId + j), 32, green, 0, -1, 1, "an id over the live texture's storage"));
        CHECK_EQ(images(), base + 1);
    }
    // The last live texture goes: so does the image, and every id reads the dummy.
    api.nvnTextureFinalize(sets.back()->obj.get());
    CHECK_EQ(images(), base);
    for (int i = 0; i < kSets; ++i) CHECK(all_pixels(frame(kFirstId + i), 32, 0, 0, -1, 1, "a finalized id, no live texture on its storage"));
    CHECK_EQ(images(), base);
    CHECK_EQ(app.validation().errors, 0ull);
}

// [gfx] own_renderer: a compute result that only the pool copy holds stays there over a picture of ours, also when our own shapes lie in it.
// The last one here: it shows pictures, and for 100 ms after one a draw whose shaders are not ready is skipped ([nvn] gpl_async).
NXTEST(our_picture_leaves_compute_results_where_they_are) {
    REQUIRE(cache_ready());
    struct Settings {
        Settings() {
            config_set("gfx", "own_renderer", "true");
            config_set("gfx", "own_pipeline_cache", "");
            config_set("gfx", "own_pipelines_wait", "true");    // ours is there in the first pictures, also when the driver has to compile
            config_set("gfx", "own_renderer_view", "own");
            own::configure();
        }
        ~Settings() {
            config_set("gfx", "own_renderer", "false");
            config_set("gfx", "own_pipelines_wait", "false");
            own::configure();
        }
    } settings;
    // Only memory in the runtime's heap gets a pool copy: the CPU's writes must be known.
    constexpr uint64_t kBytes = 1 << 20;
    struct Heap {
        bool ok = nxrt::mem::init() && nxrt::mem::heap_create(64ull << 20) && nxrt::mem::heap_commit(0, kBytes);
        ~Heap() { nxrt::mem::shutdown(); }
    } heap;
    REQUIRE(heap.ok);
    App app;
    App::Opts o;
    o.width = kW;
    o.height = kH;
    REQUIRE_WHY(app.init(o), app.error.c_str());
    const VkPhysicalDeviceType type = app.dev->properties().deviceType;
    if (type == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU || type == VK_PHYSICAL_DEVICE_TYPE_CPU) {
        nxtest::skip("no pool copies on a device that shares the system's memory (nvn_mirror_cap.h)");
        return;
    }
    auto& api = app.api;
    App::ShaderBlob cs = blob(push_cs_block(), "compute");
    auto push = nvn2_proc<PushFn>("nvnCommandBufferPushComputeConstants");
    REQUIRE(push);
    auto prog = app.make_program({&cs});
    auto target = app.make_texture_2d(NVN_FORMAT_RGBA8_SRGB, 64, 64, NVN_TEXTURE_FLAGS_COMPRESSIBLE);
    REQUIRE(prog && target);
    // The step binds all of it and writes the indices of a square over a quarter of the picture: two words that are pushed, and its number of
    // groups. Memory has six times the same corner there, so the square is drawn only by who reads the step's result.
    struct Shape {
        uint32_t words[16] = {};
        float corners[4][3] = {{0, 0, 0}, {0, 1, 0}, {1, 0, 0}, {1, 1, 0}};
    } shape;
    NVNmemoryPool tracked = {};
    struct Finalize {
        App& app;
        NVNmemoryPool* pool;
        ~Finalize() {
            app.finish();
            app.api.nvnMemoryPoolFinalize(pool);
        }
    };
    NVNmemoryPoolBuilder builder;
    api.nvnMemoryPoolBuilderSetDevice(&builder, app.device.get());
    api.nvnMemoryPoolBuilderSetDefaults(&builder);
    api.nvnMemoryPoolBuilderSetStorage(&builder, reinterpret_cast<void*>(nxrt::mem::kHeapBase), kBytes);
    api.nvnMemoryPoolBuilderSetFlags(&builder, NVN_MEMORY_POOL_FLAGS_CPU_UNCACHED | NVN_MEMORY_POOL_FLAGS_GPU_CACHED);
    REQUIRE(api.nvnMemoryPoolInitialize(&tracked, &builder));
    const Finalize finalize{app, &tracked};
    App::Buf held;
    held.address = api.nvnMemoryPoolGetBufferAddress(&tracked);
    held.ptr = reinterpret_cast<uint8_t*>(nxrt::mem::kHeapBase);
    const App::Buf back = app.make_buffer(64 * 64 * 4);
    std::memcpy(held.ptr, &shape, sizeof shape);
    std::memcpy(held.ptr + 256, shape.corners, sizeof shape.corners);
    // With `bytes` beyond the corners themselves the range goes on in the next page.
    const auto scene = [&](uint64_t bytes, uint64_t offset = offsetof(Shape, corners)) {
        auto s = std::make_shared<own::Scene>();
        s->width = s->height = 64;
        for (int i = 0; i < 4; ++i) s->view_projection[i * 5] = 1.0f;
        own::Geometry g;
        g.index_address = held.address;
        g.index_count = 6;
        g.position = {held.address + offset, bytes, 12, VK_FORMAT_R32G32B32_SFLOAT};
        own::Instance i;
        i.world[0] = i.world[5] = i.world[10] = 1;
        i.world[3] = i.world[7] = -1;
        i.world[11] = 0.5f;
        s->draws.push_back({g, 0, 1});
        s->instances.push_back(i);
        auto f = std::make_shared<own::FrameScene>();
        f->world = std::move(s);
        return std::shared_ptr<const own::FrameScene>(std::move(f));
    };
    const auto within = scene(sizeof shape.corners), beyond = scene(8192 - offsetof(Shape, corners));
    auto cb = app.make_cmdbuf();
    REQUIRE(cb != nullptr);
    NVNcommandBuffer* c = cb->obj.get();
    const uint64_t at = reinterpret_cast<uint64_t>(c);
    const NVNcopyRegion whole = {0, 0, 0, 64, 64, 1};
    uint32_t n = 0;
    struct Seen { bool ok = false, holds = false, ours = false, square = false, shadow = false; uint64_t bytes = 0; };
    const auto picture = [&](const std::shared_ptr<const own::FrameScene>& s, bool pair = false) -> Seen {
        const int idx = app.acquire();
        const uint64_t before = gpu::out_bytes_total();
        api.nvnCommandBufferBeginRecording(c);
        api.nvnCommandBufferBindProgram(c, prog.get(), NVN_SHADER_STAGE_COMPUTE_BIT);
        api.nvnCommandBufferBindStorageBuffer(c, NVN_SHADER_STAGE_COMPUTE, 0, held.address, 256);
        uint32_t words[28] = {1 | 2 << 16, 3 | 2 << 16};
        if (s->light) {   // both triangles of the caster, with the last two indices (1, 0) from the group count
            words[0] = 2 << 16;
            words[1] = 3 | 3 << 16;
        }
        words[27] = ++n;
        push(c, 0, 0, sizeof words, words);
        api.nvnCommandBufferDispatchCompute(c, 1, 1, 1);
        if (pair) {
            api.nvnCommandBufferBindStorageBuffer(c, NVN_SHADER_STAGE_COMPUTE, 0, held.address + kBytes - 4096, 256);
            api.nvnCommandBufferDispatchCompute(c, 1, 1, 1);
        }
        api.nvnCommandBufferBarrier(c, NVN_BARRIER_ORDER_PRIMITIVES_BIT);
        NVNtexture* t[] = {target->obj.get()};
        api.nvnCommandBufferSetRenderTargets(c, 1, t, nullptr, nullptr, nullptr);
        const float red[4] = {1, 0, 0, 1};
        api.nvnCommandBufferClearColor(c, 0, red, NVN_CLEAR_COLOR_MASK_RGBA);
        const auto graph = own::new_graph_frame();
        CHECK(own::put_mark(at, own::Mark::Finished, graph) && own::put_mark(at, own::Mark::Place, graph, s));
        api.nvnCommandBufferCopyTextureToBuffer(c, target->obj.get(), nullptr, &whole, back.address, 0);
        app.end_and_submit(*cb);
        std::vector<uint8_t> window;
        if (!app.present_and_capture(idx, &window)) return {};
        app.finish();
        Seen seen;
        seen.ok = true;
        seen.holds = gpu::out_holds(held.address, 256);
        seen.bytes = gpu::out_bytes_total() - before;
        if (pair && seen.bytes) CHECK(!gpu::out_holds(held.address + kBytes - 4096, 256));
        const uint8_t* px = back.ptr;
        const auto pixel = [&](int x, int y) { const uint8_t* p = px + (y * 64 + x) * 4; return p[0] | p[1] << 8 | p[2] << 16; };
        const int sky = pixel(48, 48), low = pixel(16, 16), high = pixel(16, 48);
        seen.ours = sky != 0x0000ff;
        seen.square = (low != sky) != (high != sky);   // in one of the two corners
        seen.shadow = (pixel(19, 32) & 255) + 30 < (pixel(35, 32) & 255);
        std::printf("    %u: held %d, sent back %llu, sky %06x, corners %06x %06x\n", n, seen.holds, static_cast<unsigned long long>(seen.bytes), sky, low, high);
        return seen;
    };
    for (int i = 0; i < 12; ++i) {
        const Seen seen = picture(within, true);
        REQUIRE(seen.ok);
        if (i < 4) continue;                     // our pipelines and the copy of the pool come first
        CHECK(seen.holds && !seen.bytes);
        CHECK(seen.ours && seen.square);
    }
    // All these inputs are between two held results. Two more marks for the very same scene need no more walks.
    auto street = std::make_shared<own::Scene>();
    for (int i = 0; i < 1300; ++i) {
        own::Geometry g;
        const uint64_t base = held.address + 65536 + 512 * (i / 2);
        g.index_address = base;
        g.index_count = 36;
        g.position = {base + 80, 432, 36, VK_FORMAT_R32G32B32_SFLOAT};
        g.normal = {base + 92, 420, 36, VK_FORMAT_R32G32B32_SFLOAT};
        g.tangent = {base + 104, 408, 36, VK_FORMAT_R16G16B16A16_SNORM};
        g.uv = {base + 112, 400, 36, VK_FORMAT_R16G16_SFLOAT};
        (i < 600 ? street->draws : street->shadow_draws).push_back({g, 0, 1});
    }
    auto a = std::make_shared<own::FrameScene>();
    a->world = street;
    const std::shared_ptr<const own::FrameScene> views[] = {a, std::make_shared<own::FrameScene>(*a)};
    gpu::run_on_render_thread([&] {
        CHECK(gpu::out_holds(held.address, 256) && gpu::out_holds(held.address + kBytes - 4096, 256));
        gpu::OutGap gap;
        CHECK(!gap.overlaps(held.address + 65536, 512));
        CHECK_EQ(gap.lo, held.address + 4096);
        CHECK_EQ(gap.hi, held.address + kBytes - 4096);
        CHECK(gap.overlaps(gap.lo - 1, 2) && gap.overlaps(gap.hi - 1, 2));
        CHECK_EQ(gpu::own_geometry_checks_for_test(views[0]), 650);
        CHECK_EQ(gpu::own_geometry_checks_for_test(views[0]), 0);
        CHECK_EQ(gpu::own_geometry_checks_for_test(views[1]), 650);
        // The first index range shares a page with a result. Walk all the distinct shapes at every mark.
        auto distinct = std::make_shared<own::Scene>(*street);
        for (auto* list : {&distinct->draws, &distinct->shadow_draws})
            for (size_t i = 1; i < list->size(); i += 2) (*list)[i].geometry.index_address += 2;
        distinct->draws.front().geometry.index_address = held.address + 256;
        auto one = std::make_shared<own::FrameScene>();
        one->world = distinct;
        const std::shared_ptr<const own::FrameScene> unique[] = {one, std::make_shared<own::FrameScene>(*one)};
        for (int mark = 0; mark < 3; ++mark) CHECK_EQ(gpu::own_geometry_checks_for_test(unique[0]), 1300);
        if (std::getenv("NXRT_TEST_GEOMETRY_COST")) {
            const auto price = [](const auto& pictures, int expected) {
                constexpr int frames = 4000;
                int total = 0;
                const auto start = std::chrono::steady_clock::now();
                for (int i = 0; i < frames; ++i)
                    for (int mark = 0; mark < 3; ++mark) total += gpu::own_geometry_checks_for_test(pictures[i % 2]);
                const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
                std::printf("    held results, 1300 shapes, three marks: %.5f ms per picture, %d geometry checks\n", ms / frames, total / frames);
                CHECK_EQ(total, expected * frames);
            };
            price(views, 650);
            price(unique, 3900);
        }
    });
    // The positions start just past the held bytes. Sharing their page alone must not force a copy.
    std::memset(held.ptr + 4096, 1, 4096);
    const Seen adjacent = picture(scene(8192 - 256, 256));
    CHECK(adjacent.ok && adjacent.ours && adjacent.square && adjacent.holds && !adjacent.bytes);
    // The CPU writes the page behind the result in every frame. When the copy cannot serve the whole range, send the result back
    // before drawing, including the very first time.
    int missing = 0, sent = 0;
    for (int i = 0; i < 20; ++i) {
        std::memset(held.ptr + 4096, i, 4096);
        const Seen seen = picture(beyond, true);
        REQUIRE(seen.ok);
        CHECK(seen.ours);
        if (!seen.square) ++missing;
        sent += seen.bytes != 0;
    }
    std::printf("    a range the copy cannot serve: missing %d times, sent back %d times\n", missing, sent);
    CHECK_EQ(missing, 0);
    CHECK(sent > 0);
    gpu::run_on_render_thread([&] {
        CHECK_EQ(gpu::own_geometry_checks_for_test(views[1]), 650);  // the held results changed
    });
    // Only the sun's list reaches the second page. A missed caster would leave the cached ground lit for several pictures.
    struct Ground {
        float vertex[4][6] = {{0,0,0, 0,0,1}, {1,0,0, 0,0,1}, {0,1,0, 0,0,1}, {1,1,0, 0,0,1}};
        uint16_t index[6] = {0,1,2,2,1,3};
    } ground;
    const auto floor = app.make_buffer(sizeof ground, &ground);
    auto world = std::make_shared<own::Scene>(*beyond->world);
    world->shadow_draws = std::move(world->draws);
    world->shadow_draws[0].first_instance = 1;
    world->shadow_draws[0].bounds = {{0.5f, 0.5f, 0}, {0.5f, 0.5f, 0}};
    own::Geometry g;
    g.position = {floor.address, sizeof ground.vertex, 24, VK_FORMAT_R32G32B32_SFLOAT};
    g.normal = {floor.address + 12, sizeof ground.vertex - 12, 24, VK_FORMAT_R32G32B32_SFLOAT};
    g.index_address = floor.address + offsetof(Ground, index);
    g.index_count = 6;
    world->draws = {{g, 0, 1}};
    world->instances = {{{2,0,0,-1, 0,2,0,-1, 0,0,1,0.2f}}, {{0.4f,0,0,0, 0,0.5f,0,-0.25f, 0,0,1,0.8f}}};
    auto light = std::make_shared<own::Light>();
    light->sun_direction[0] = light->sun_direction[2] = 0.70710678f;
    light->sun_direction[1] = 0;
    light->shadow_radius[0] = 1.5f;
    light->shadow_radius[1] = 4;
    auto with_shadow = std::make_shared<own::FrameScene>();
    with_shadow->world = world;
    with_shadow->light = light;
    for (int i = 0; i < 8; ++i) {
        std::memset(held.ptr + 4096, i, 4096);
        const Seen seen = picture(with_shadow);
        CHECK(seen.ok && seen.ours && seen.shadow);
    }
    CHECK_EQ(app.validation().errors, 0ull);
}
