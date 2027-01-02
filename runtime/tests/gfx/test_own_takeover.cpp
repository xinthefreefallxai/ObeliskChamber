// SPDX-License-Identifier: GPL-3.0-or-later
// [gfx] own_renderer in the game's command stream (nxrt/own_takeover.h): made-up frames go through the NVN entry points and the replay, with
// the marks where the game's side puts them. A frame here is a red "scene" in a target of its own, the marks, a white "menu" drawn on that
// target, and a copy of it to the window. Validation must report nothing.
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <sstream>
#include <thread>
#include <utility>
#include <vector>

#include "nvn_app.h"
#include "nxrt/config.h"
#include "nxrt/extras.h"
#include "nxrt/frame_limiter.h"
#include "nxrt/gfx_tuning.h"
#include "nxrt/mod_notice.h"
#include "nxrt/own_reading.h"
#include "nxrt/own_scene.h"
#include "nxrt/os/proc.h"
#include "nxrt/own_takeover.h"
#include "nxrt/render_status.h"
#include "nxrt/nvn_backend.h"
#include "api_dlss.h"
#include "nvn_gpu_internal.h"
#include "nvn_astc_gpu.h"
#include "nvn_graph_recording.h"
#include "out_of_memory.h"
#include "nvn_own.h"
#include "nvn_present_pass.h"
#include "one_pipeline_store.h"
#include "own/own_card.h"
#include "own/own_mark.h"
#include "own/own_orders.h"
#include "own/own_pipelines.h"
#include "own/own_place.h"
#include "own/own_textures.h"
#include "vk_gauges.h"
#include "video_alloc_stats.h"
#ifdef NXRT_TEST_GAME_REGISTER   // the game module is in this program (CMakeLists.txt NXRT_TEST_GAME)
#include "../../games/ObeliskChamber/tests/marked_view.h"
#endif
NXTEST_GROUP(gfx_own_takeover)

using namespace nxrt;
using namespace nvnapp;

namespace {
constexpr int kW = 64, kH = 48;
// The renderer's clear colour in 8 bits. The copy from an sRGB target to the window (RGBA8) converts to linear values, as every such copy does.
constexpr uint8_t kSkyRaw[3] = {140, 173, 209}, kSkyLinear[3] = {67, 107, 163}, kRed[3] = {255, 0, 0}, kWhite[3] = {255, 255, 255};

const uint8_t* at(const std::vector<uint8_t>& px, int x, int y) { return &px[(static_cast<size_t>(y) * kW + x) * 4]; }
bool is(const uint8_t* p, const uint8_t (&c)[3]) { return std::abs(p[0] - c[0]) <= 1 && std::abs(p[1] - c[1]) <= 1 && std::abs(p[2] - c[2]) <= 1; }

struct Vertex { float p[3]; float n[3]; };   // the normal's x and y serve as texture coordinates
struct Mesh {
    Vertex v[4] = {{{0, 0, 0}, {0, 0, 1}}, {{1, 0, 0}, {0, 0, 1}}, {{0, 1, 0}, {0, 0, 1}}, {{1, 1, 0}, {0, 0, 1}}};
    uint16_t index[6] = {0, 1, 2, 2, 1, 3};
};

struct Rig {
    App app;
    std::unique_ptr<App::CmdBuf> cb;
    std::unique_ptr<Tex> target;
    App::Buf mesh;
    int menu = 40;                           // where the menu begins
    bool from_game = false;                  // ask for ours only after the device is ready
    bool slow = false;                       // the game does not wait until our renderer is ready
    bool pools = false;                      // the frame names the game's textures and samplers, so that ours finds them by their handles
    enum { Can, Cannot, HasRefused } card = Can;   // the card of the test: ours cannot start on it, and that is known or not before the first frame

    bool make(int format, bool only = false) {
        config_set("gfx", "own_renderer", "true");
        config_set("gfx", "own_pipeline_cache", "");   // nothing is left for the next test
        config_set("gfx", "own_pipelines_wait", slow ? "false" : "true");   // ours is there in the first frame
        config_set("gfx", "own_renderer_only", only ? "true" : "false");
        config_set("gfx", "own_renderer_view", "own");
        own::configure();
        if (from_game) own::set_view(own::View::Game);
        App::Opts o;
        o.width = kW;
        o.height = kH;
        if (!app.init(o)) { std::printf("    %s\n", app.error.c_str()); return false; }
        cb = app.make_cmdbuf();
        target = app.make_texture_2d(format, kW, kH, NVN_TEXTURE_FLAGS_COMPRESSIBLE);
        const Mesh m;
        mesh = app.make_buffer(sizeof m, &m);
        // The start of ours began with the back end, on a thread of its own: on such a card it may be over already.
        const auto t0 = std::chrono::steady_clock::now();
        while (card == HasRefused && own::wanted() && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(20)) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return cb && target && (card == Cannot || own::wanted() == (card == Can && !from_game));
    }
    ~Rig() {
        if (app.dev) {                       // a test may have ended it
            const auto v = app.validation();
            if (!v.first_error.empty()) std::printf("      first error: %s\n", v.first_error.c_str());
            CHECK_EQ(v.errors, 0ull);
            CHECK_EQ(v.warnings, 0ull);
        }
        app.shutdown();
        config_set("gfx", "own_renderer", "false");
        own::configure();
        CHECK(!own::enabled() && !own::only());
        config_set("gfx", "own_renderer_only", "false");
    }
    uint64_t command() const { return reinterpret_cast<uint64_t>(cb->obj.get()); }

    // A square over the lower left quarter of the picture, seen by a camera of the given shape.
    std::shared_ptr<const own::FrameScene> scene(uint32_t w = 2 * kW, uint32_t h = 2 * kH, uint64_t texture = 0) const {
        auto s = std::make_shared<own::Scene>();
        s->width = w;
        s->height = h;
        for (int i = 0; i < 4; ++i) s->view_projection[i * 5] = 1.0f;
        own::Geometry g;
        g.index_address = mesh.address + offsetof(Mesh, index);
        g.index_count = 6;
        g.position = {mesh.address, sizeof(Vertex) * 4, sizeof(Vertex), VK_FORMAT_R32G32B32_SFLOAT};
        g.normal = {mesh.address + 12, sizeof(Vertex) * 4 - 12, sizeof(Vertex), VK_FORMAT_R32G32B32_SFLOAT};
        own::Instance i;
        i.world[0] = i.world[5] = i.world[10] = 1;
        i.world[3] = i.world[7] = -1;
        i.world[11] = 0.5f;
        if (texture) {
            g.uv = {mesh.address + 12, sizeof(Vertex) * 4 - 12, sizeof(Vertex), VK_FORMAT_R32G32_SFLOAT};
            own::Material m;
            m.id = i.material = 5;
            m.layers[0].color = texture;
            i.material_index = 0;
            s->materials.push_back(m);
        }
        s->draws.push_back({g, 0, 1});
        s->instances.push_back(i);
        auto f = std::make_shared<own::FrameScene>();
        f->world = std::move(s);
        return f;
    }

    // One frame. scene null: no Place mark. The menu covers the rows and columns from `menu`, 8 on (16 x 8).
    // px null: it is only presented, and the renderer's one place for a screenshot stays free.
    bool frame(std::shared_ptr<const own::FrameScene> s, std::vector<uint8_t>* px, bool finished = true) {
        auto& api = app.api;
        NVNcommandBuffer* c = cb->obj.get();
        const int idx = app.acquire();
        api.nvnCommandBufferBeginRecording(c);
        if (pools) {
            api.nvnCommandBufferSetTexturePool(c, app.tex_pool.get());
            api.nvnCommandBufferSetSamplerPool(c, app.smp_pool.get());
        }
        NVNtexture* t[] = {target->obj.get()};
        api.nvnCommandBufferSetRenderTargets(c, 1, t, nullptr, nullptr, nullptr);
        api.nvnCommandBufferSetViewport(c, 0, 0, kW, kH);
        api.nvnCommandBufferSetScissor(c, 0, 0, kW, kH);
        const float red[4] = {1, 0, 0, 1}, white[4] = {1, 1, 1, 1};
        api.nvnCommandBufferClearColor(c, 0, red, NVN_CLEAR_COLOR_MASK_RGBA);
        const auto graph = own::new_graph_frame();
        const size_t used = api.nvnCommandBufferGetCommandMemoryUsed(c);
        if (finished) CHECK(own::put_mark(command(), own::Mark::Finished, graph));
        if (s) CHECK(own::put_mark(command(), own::Mark::Place, graph, s));
        CHECK_EQ(api.nvnCommandBufferGetCommandMemoryUsed(c), used);   // the game's command memory is not touched
        api.nvnCommandBufferSetScissor(c, menu, 8, 16, 8);
        api.nvnCommandBufferClearColor(c, 0, white, NVN_CLEAR_COLOR_MASK_RGBA);
        const NVNcopyRegion all = {0, 0, 0, kW, kH, 1};
        api.nvnCommandBufferCopyTextureToTexture(c, target->obj.get(), nullptr, &all, app.window_textures[idx]->obj.get(), nullptr, &all, 0);
        app.end_and_submit(*cb);
        if (px) return app.present_and_capture(idx, px);
        api.nvnQueuePresentTexture(app.queue.get(), app.window.get(), idx);
        app.finish();
        return true;
    }
};
}  // namespace

NXTEST(scene_explanation) {
    using own::Shown;
    using own::View;
    using render_status::Picture;
    using nvn::be::gpu::scene_status;
    constexpr struct { Shown shown; Picture picture; const char* words; } cases[] = {
        {Shown::Nothing, Picture::None, "No 3D scene"}, {Shown::No3D, Picture::None, "No 3D scene"},
        {Shown::NoPlace, Picture::Game, "{renderer}"}, {Shown::Marked, Picture::Game, "{renderer}"},
        {Shown::Refused, Picture::Game, "{renderer}"}, {Shown::Held, Picture::Game, "previous Game"},
        {Shown::Empty, Picture::None, "No 3D scene"}, {Shown::Unsure, Picture::Game, "{renderer}"},
        {Shown::NotRead, Picture::Game, "{renderer}"}, {Shown::NoRecording, Picture::Game, "{renderer}"},
        {Shown::Unreadable, Picture::Game, "{renderer}"}, {Shown::Changed, Picture::Game, "{renderer}"},
        {Shown::AfterFinished, Picture::Game, "{renderer}"}, {Shown::HiddenGround, Picture::Game, "{renderer}"},
        {Shown::Views, Picture::Game, "{renderer}"}, {Shown::CannotGoIn, Picture::Game, "{renderer}"},
        {Shown::NoTarget, Picture::Game, "{renderer}"}, {Shown::OtherShape, Picture::Game, "aspect ratios"},
        {Shown::Late, Picture::Game, "{renderer}"}, {Shown::Second, Picture::Game, "{renderer}"},
        {Shown::Starting, Picture::Game, "preparing this scene"}, {Shown::NotDrawn, Picture::Game, "could not draw"},
        {Shown::Black, Picture::Native, "no picture"}, {Shown::Left, Picture::Native, "no picture"}, {Shown::Older, Picture::Native, "previous {renderer}"}, {Shown::Again, Picture::Native, "previous {renderer}"},
        {Shown::StoodIn, Picture::Native, "previous {renderer}"}, {Shown::Kept, Picture::Native, "previous {renderer}"},
        {Shown::Ours, Picture::Native, ""}, {Shown::Covered, Picture::Game, "over the {renderer}"},
        {Shown::Dropped, Picture::None, "discarded"},
    };
    static_assert(std::size(cases) == static_cast<size_t>(Shown::Count));
    for (size_t i = 0; i < std::size(cases); ++i) {
        const auto& c = cases[i];
        CHECK(static_cast<size_t>(c.shown) == i);
        const auto s = scene_status(c.shown, View::Own, nullptr, true);
        CHECK(s.picture == c.picture && std::strstr(s.why, c.words));
    }
    CHECK(scene_status(Shown::Ours, View::Game, nullptr, true).picture == Picture::Native);
    CHECK(scene_status(Shown::Kept, View::Split, nullptr, false).picture == Picture::Split);
    CHECK(scene_status(Shown::Ours, View::Split, nullptr, false).picture == Picture::Split);
    CHECK(!*scene_status(Shown::Ours, View::Own, nullptr, true).why);
    for (bool whole : {true, false})
        CHECK(std::strstr(scene_status(Shown::Ours, View::Own, nullptr, whole, true).why, "Some objects"));
    CHECK(!std::strstr(scene_status(Shown::Kept, View::Own, nullptr, true, true).why, "Some objects"));
    CHECK(std::strstr(scene_status(Shown::Nothing, View::Game, nullptr, false).why, "comparison view"));
    CHECK(!std::strcmp(scene_status(Shown::Nothing, View::Game, "No hooks", false).why, "No hooks"));
}

NXTEST(live_render_state_follows_the_picture) {
    using namespace render_status;
    Rig r;
    REQUIRE(r.make(NVN_FORMAT_RGBA8_SRGB));
    // Simulate a translated evaluation under the picture, then one frame with no evaluation at all.
    set_upscaler(Backend::Dlss, Backend::Dlss, 10, 12, 20, 24);
    REQUIRE(r.frame(r.scene(kW / 2, kH / 2), nullptr));
    const auto s = live_snapshot();
    CHECK(s.picture == Picture::Native && !*s.why);
    CHECK(s.seen && s.actual == Backend::Taau && !s.fallback);
    CHECK(snapshot().actual == Backend::Dlss);   // the comparison still knows what the game ran
    CHECK(s.render_w == kW / 2 && s.render_h == kH / 2 && s.percent == 50);
    CHECK(s.output_w == kW && s.output_h == kH);
    REQUIRE(r.frame(r.scene(kW, kW), nullptr));
    const auto refused = live_snapshot();
    CHECK(refused.picture == Picture::Game && std::strstr(refused.why, "aspect ratios") && !refused.seen);
    CHECK(!std::strcmp(refused.detail, own::shown_name(own::Shown::OtherShape)));

    own::set_view(own::View::Split);
    nvn::backend_set_upscaler("bilinear");
    const bool split = r.frame(r.scene(), nullptr);
    nvn::backend_set_upscaler(nullptr);
    REQUIRE(split);
    const auto both = live_snapshot();
    CHECK(both.picture == Picture::Split && both.actual == Backend::Bilinear && both.configured == Backend::Bilinear);
    CHECK(both.render_w == kW && both.render_h == kH);   // a larger scene is clamped to the target

    own::set_view(own::View::Game);
    set_upscaler(Backend::Auto, Backend::Xess, 32, 24, kW, kH);
    REQUIRE(r.frame(r.scene(), nullptr));
    const auto game = live_snapshot();
    CHECK(game.picture == Picture::Game && std::strstr(game.why, "comparison view") && game.actual == Backend::Xess && !game.fallback);
    REQUIRE(r.frame(nullptr, nullptr));
    CHECK(!live_snapshot().seen);   // no stale backend on a menu
}

NXTEST(live_state_keeps_the_backend_and_its_reason_together) {
    using namespace render_status;
    const Scene scene{Picture::Native, "", Backend::Auto, Backend::Dlss, Backend::Taau, 960, 540, 1920, 1080};
    set_screen(2560, 1440, false, scene);
    set_screen(2560, 1440, true, {});
    const auto s = live_snapshot();
    CHECK(s.picture == Picture::Native && s.fallback && std::strstr(s.reason, "DLSS"));
    CHECK(s.configured == Backend::Auto && s.actual == Backend::Taau && s.percent == 50 && s.failed_native == Backend::Dlss);
    set_upscaler(Backend::Auto, Backend::Taau, 640, 360, 1280, 720, "Game fallback");
    set_screen(2560, 1440, false, {});
    const auto game = live_snapshot();
    CHECK(game.failed_native == Backend::Unknown);
    CHECK(game.picture == Picture::Game && game.fallback && !std::strcmp(game.reason, "Game fallback"));
    CHECK(game.render_w == 640 && game.output_w == 1280 && game.screen_w == 2560);
    set_upscaler(Backend::Auto, Backend::Taau, 640, 360, 1280, 720);
    set_screen(2560, 1440, false, {});
    CHECK(!live_snapshot().fallback && !live_snapshot().reason[0]);
    set_screen(2560, 1440, false, {Picture::Native, "", Backend::Dlss, Backend::Dlss, Backend::Unknown, 1280, 720, 1280, 720});
    const auto plain = live_snapshot();
    CHECK(plain.seen && plain.actual == Backend::Unknown && !plain.fallback && !plain.reason[0] && plain.failed_native == Backend::Unknown);
    set_screen(2560, 1440, false, {Picture::None, "discarded"});
    CHECK(!live_snapshot().seen && !live_snapshot().reason[0]);
    set_upscaler(Backend::Taau, Backend::Taau, 640, 360, 1280, 720);
    skip_screen();
    set_screen(2560, 1440, false, {});
    CHECK(!live_snapshot().seen);
}

NXTEST(under_the_menus) {
    for (const int format : {NVN_FORMAT_RGBA8_SRGB, NVN_FORMAT_RGBA8}) {
        Rig r;
        REQUIRE(r.make(format));
        const auto& kSky = format == NVN_FORMAT_RGBA8_SRGB ? kSkyLinear : kSkyRaw;
        std::vector<uint8_t> px;
        for (int i = 0; i < 6; ++i) REQUIRE(r.frame(r.scene(), &px));   // more frames than the renderer has slots
        std::printf("    format %d: %d %d %d, square %d %d %d\n", format, at(px, 48, 40)[0], at(px, 48, 40)[1], at(px, 48, 40)[2], at(px, 10, 40)[0], at(px, 10, 40)[1],
                    at(px, 10, 40)[2]);
        CHECK(is(at(px, 48, 40), kSky));                 // ours, with nothing in the lower right
        CHECK(is(at(px, 10, 4), kSky));                  // the first row is the top here
        CHECK(!is(at(px, 10, 40), kSky) && !is(at(px, 10, 40), kRed));   // the square
        CHECK(is(at(px, 44, 12), kWhite));               // the menu is on top
        CHECK(is(at(px, 39, 12), kSky) && is(at(px, 56, 12), kSky));

        // The game's picture stays: no scene, no finished picture, a view of another shape, and the game's view.
        const auto the_games = [&](const std::vector<uint8_t>& p) { return is(at(p, 48, 40), kRed) && is(at(p, 10, 40), kRed) && is(at(p, 44, 12), kWhite); };
        REQUIRE(r.frame(nullptr, &px));
        CHECK(the_games(px));
        REQUIRE(r.frame(r.scene(), &px, false));
        CHECK(the_games(px));
        REQUIRE(r.frame(r.scene(kW, kW), &px));
        CHECK(the_games(px));
        own::set_view(own::View::Game);
        REQUIRE(r.frame(r.scene(), &px));
        CHECK(the_games(px));

        // Split: ours on the left half. The menu lies over the game's half.
        own::set_view(own::View::Split);
        REQUIRE(r.frame(r.scene(), &px));
        CHECK(is(at(px, 31, 4), kSky) && is(at(px, 32, 4), kRed) && is(at(px, 48, 40), kRed) && is(at(px, 44, 12), kWhite));
        CHECK(!is(at(px, 10, 40), kSky) && !is(at(px, 10, 40), kRed));

        // Nothing is being recorded, or it is no command buffer at all.
        CHECK(!own::put_mark(r.command(), own::Mark::Place, own::new_graph_frame(), r.scene()));
        CHECK(!own::put_mark(0, own::Mark::Place, own::new_graph_frame()));
        CHECK(!own::put_mark(8, own::Mark::Place, own::new_graph_frame()));
    }
}

// The card gets the first parts of our picture while the rest is still being recorded: more submissions, the same picture.
NXTEST(our_picture_goes_in_parts) {
    const nvnapp::EachOnItsOwn each_on_its_own;
    std::vector<uint8_t> whole;
    for (const uint32_t early : {0u, 7u, 3u, 0u}) {   // and back: it is read again when our renderer starts again
        config_set("gfx", "own_early_parts", std::to_string(early).c_str());
        Rig r;
        const bool made = r.make(NVN_FORMAT_RGBA8_SRGB);
        const auto scene = std::make_shared<own::FrameScene>(*r.scene());
        const auto world = std::make_shared<own::Scene>(*scene->world);
        world->capsules.push_back({});       // with one there is a step for what lies on surfaces, so all three places are met
        scene->world = world;
        const uint64_t before = nvn::be::gpu::split_count();
        std::vector<uint8_t> px;
        bool drawn = made;
        for (int i = 0; i < 8 && drawn; ++i) drawn = r.frame(scene, &px);   // more frames than the renderer has slots
        config_set("gfx", "own_early_parts", "3");   // the default again; it is read when the first of them is drawn
        REQUIRE(drawn);
        const uint64_t parts = nvn::be::gpu::split_count() - before;
        std::printf("    %u: %llu parts in 8 frames\n", early, static_cast<unsigned long long>(parts));
        CHECK(is(at(px, 48, 40), kSkyLinear) && !is(at(px, 10, 40), kSkyLinear) && is(at(px, 44, 12), kWhite));
        CHECK_EQ(parts, 8ull * static_cast<uint64_t>(std::popcount(early)));
        if (whole.empty()) whole = px;
        CHECK(px == whole);
    }
}

// The same with light in the air, the sheet behind a weapon: it is drawn after the solid things, so parts end before it and after it.
NXTEST(parts_and_a_sheet_of_light) {
    const nvnapp::EachOnItsOwn each_on_its_own;
    config_set("gfx", "own_renderer_parts", "world,effects,particles,surfaces,capsules");   // without the smoothing, which is a little different in every frame
    std::vector<uint8_t> whole;
    for (const uint32_t early : {0u, 7u, 3u, 0u}) {
        config_set("gfx", "own_early_parts", std::to_string(early).c_str());
        Rig r;
        const bool made = r.make(NVN_FORMAT_RGBA8_SRGB, true);   // so that a texture which only ours uses is brought up to date
        r.pools = true;
        auto tex = made ? r.app.make_texture_2d(NVN_FORMAT_RGBA8, 16, 16) : nullptr;
        const auto scene = std::make_shared<own::FrameScene>(*r.scene());
        const auto world = std::make_shared<own::Scene>(*scene->world);
        const float projection[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0.1f, 0, 0, -1, 1};   // the camera is at z = 1, the square at 0
        std::copy_n(projection, 16, world->view_projection);
        world->instances[0].world[11] = 0;
        world->capsules.push_back({});       // as above: all three places are met
        const auto effects = std::make_shared<own::Effects>();
        effects->exposure.automatic = false;
        effects->bloom.strength = 0;
        scene->world = world;
        scene->effects = effects;
        std::vector<uint8_t> dark, px;
        bool drawn = tex && r.frame(scene, &dark);
        uint64_t parts = 0;
        if (drawn) {
            std::memset(tex->pool->base() + tex->offset, 255, tex->size);
            nvn::be::GuestHeader header;
            std::memcpy(&header, tex->obj.get(), sizeof header);
            own::LightSheet sheet;           // in the upper left quarter
            sheet.picture = (r.app.texture_handle(tex->id, r.app.make_nearest_sampler()) & 0xffffffffu) | uint64_t{own::texture_tag(reinterpret_cast<uint64_t>(header.host))} << 32;
            for (int i = 0; i < 3; ++i) sheet.lines.push_back({{-0.9f + 0.2f * i, 0.2f, 0}, {-0.9f + 0.2f * i, 0.8f, 0}, 0.5f * i});
            const auto lit = std::make_shared<own::Scene>(*world);
            lit->sheets = {sheet};
            const auto with_light = std::make_shared<own::FrameScene>(*scene);
            with_light->world = lit;
            const uint64_t before = nvn::be::gpu::split_count();
            for (int i = 0; i < 8 && drawn; ++i) drawn = r.frame(with_light, &px);
            parts = nvn::be::gpu::split_count() - before;
        }
        config_set("gfx", "own_early_parts", "3");   // the default again; it is read when the first of them is drawn
        CHECK(drawn);
        if (!drawn) break;
        std::printf("    %u: %llu parts in 8 frames, the light %d over %d\n", early, static_cast<unsigned long long>(parts), at(px, 10, 12)[1], at(dark, 10, 12)[1]);
        CHECK(at(px, 10, 12)[1] > at(dark, 10, 12)[1] + 20);
        CHECK(std::memcmp(at(px, 48, 40), at(dark, 48, 40), 3) == 0 && is(at(px, 44, 12), kWhite));
        CHECK(std::memcmp(at(px, 10, 40), at(px, 48, 40), 3) != 0);      // the square stands before the sky
        CHECK_EQ(parts, 8ull * static_cast<uint64_t>(std::popcount(early)));
        if (whole.empty()) whole = px;
        CHECK(px == whole);
    }
    config_set("gfx", "own_renderer_parts", "all");
}

// The queue says no to one of those parts, twice: what comes after it counts on it, so the rest of that frame is dropped, and ours is drawn anew in the next one.
// Taken at the second try, that frame is like any other.
static std::atomic<int> g_fails_in{0}, g_fails{0};   // the so-manieth submission from now on, and how often in a row
static PFN_vkQueueSubmit2 g_real_submit = nullptr;
static VkResult VKAPI_CALL submit_and_fail(VkQueue queue, uint32_t count, const VkSubmitInfo2* submits, VkFence fence) {
    if (g_fails_in.load() > 0 && g_fails_in.fetch_sub(1) == 1) {
        if (--g_fails > 0) g_fails_in = 1;
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    return g_real_submit(queue, count, submits, fence);
}
NXTEST(a_part_that_is_refused) {
    const nvnapp::EachOnItsOwn each_on_its_own;
    using own::Shown;
    config_set("gfx", "own_early_parts", "7");
    Rig r;
    const bool made = r.make(NVN_FORMAT_RGBA8_SRGB);
    const auto scene = std::make_shared<own::FrameScene>(*r.scene());
    const auto world = std::make_shared<own::Scene>(*scene->world);
    world->capsules.push_back({});               // as above: three parts before the last one
    scene->world = world;
    std::vector<uint8_t> px;
    const auto frame = [&] {
        const uint32_t n = own::frame_number();
        CHECK(r.frame(scene, &px));
        r.app.finish();
        return own::shown_in(n);
    };
    bool ours = made;
    for (int i = 0; i < 4 && ours; ++i) ours = frame() == Shown::Ours;
    config_set("gfx", "own_early_parts", "3");   // the default again; it is read when the first of them is drawn
    REQUIRE(ours);
    // Not at the edges of the square: the smoothing starts anew after a part that was refused.
    const auto is_ours = [&] { return is(at(px, 48, 40), kSkyLinear) && !is(at(px, 10, 40), kSkyLinear) && !is(at(px, 10, 40), kRed) && is(at(px, 44, 12), kWhite); };
    CHECK(is_ours());
    g_real_submit = std::exchange(vkQueueSubmit2, submit_and_fail);
    for (int part = 1; part <= 3; ++part) {
        g_fails = 1;
        g_fails_in = part;
        CHECK(frame() == Shown::Ours && is_ours());
        CHECK_EQ(g_fails_in.load(), 0);
        g_fails = 2;
        g_fails_in = part;
        CHECK(frame() == Shown::Dropped);
        CHECK_EQ(g_fails_in.load(), 0);
        for (int i = 0; i < 2; ++i) CHECK(frame() == Shown::Ours && is_ours());
    }
    vkQueueSubmit2 = g_real_submit;
}

// The driver refuses to begin or to end a buffer for commands: nothing more is recorded into it and it is not handed over, what is left of that submission is
// dropped, and all that waits for it goes on. Later frames are as ever.
struct RefusingDriver {
    enum class What { Begin, End, Submit };
    What what = What::Begin;
    int in = 0, times = 0;                   // the so-manieth call from now on, and how many of them in a row
    int refused = 0, misused = 0;            // buffers used although they were refused
    bool again = false;                      // the buffer of a refused submission may be handed over once more
    bool only_copies = false;                // of the ends only that of a buffer with a copy out of an image: what is made at its first use has commands of its own
    RefusingDriver() {
        me = this;
        begin = std::exchange(vkBeginCommandBuffer, [](VkCommandBuffer cb, const VkCommandBufferBeginInfo* i) -> VkResult {
            if (me->says_no(What::Begin, cb)) return VK_ERROR_OUT_OF_HOST_MEMORY;
            const VkResult r = me->begin(cb, i);
            if (r == VK_SUCCESS && cb == me->bad) me->bad = VK_NULL_HANDLE;
            return r;
        });
        end = std::exchange(vkEndCommandBuffer, [](VkCommandBuffer cb) -> VkResult {
            me->uses(cb);
            const VkResult r = me->end(cb);  // so that validation knows it as ended
            if (me->only_copies && cb != me->copies) return r;
            return me->says_no(What::End, cb) ? VK_ERROR_OUT_OF_HOST_MEMORY : r;
        });
        submit = std::exchange(vkQueueSubmit2, [](VkQueue q, uint32_t n, const VkSubmitInfo2* s, VkFence f) -> VkResult {
            for (uint32_t i = 0; i < n; ++i)
                for (uint32_t k = 0; k < s[i].commandBufferInfoCount; ++k) {
                    if (std::exchange(me->again, false) && s[i].pCommandBufferInfos[k].commandBuffer == me->bad) me->bad = VK_NULL_HANDLE;
                    me->uses(s[i].pCommandBufferInfos[k].commandBuffer);
                }
            if (n && s->commandBufferInfoCount == 1 && me->says_no(What::Submit, s->pCommandBufferInfos->commandBuffer)) {
                me->again = me->refused == 1;
                return VK_ERROR_OUT_OF_DEVICE_MEMORY;
            }
            return me->submit(q, n, s, f);
        });
        barrier = std::exchange(vkCmdPipelineBarrier2, [](VkCommandBuffer cb, const VkDependencyInfo* i) {
            if (me->uses(cb)) me->barrier(cb, i);
        });
        copy = std::exchange(vkCmdCopyImageToBuffer, [](VkCommandBuffer cb, VkImage i, VkImageLayout l, VkBuffer b, uint32_t n, const VkBufferImageCopy* r) {
            me->copies = cb;
            me->copy(cb, i, l, b, n, r);
        });
        draw = std::exchange(vkCmdBeginRendering, [](VkCommandBuffer cb, const VkRenderingInfo* i) {
            me->uses(cb);
            me->draw(cb, i);
        });
    }
    ~RefusingDriver() {
        vkBeginCommandBuffer = begin;
        vkEndCommandBuffer = end;
        vkQueueSubmit2 = submit;
        vkCmdPipelineBarrier2 = barrier;
        vkCmdCopyImageToBuffer = copy;
        vkCmdBeginRendering = draw;
    }

private:
    bool says_no(What w, VkCommandBuffer cb) {
        if (w != what || in <= 0 || --in) return false;
        if (--times > 0) in = 1;
        ++refused;
        bad = cb;
        return true;
    }
    bool uses(VkCommandBuffer cb) {
        misused += cb == bad;
        return cb != bad;
    }
    static inline RefusingDriver* me = nullptr;
    VkCommandBuffer bad = VK_NULL_HANDLE, copies = VK_NULL_HANDLE;
    PFN_vkBeginCommandBuffer begin;
    PFN_vkEndCommandBuffer end;
    PFN_vkQueueSubmit2 submit;
    PFN_vkCmdPipelineBarrier2 barrier;
    PFN_vkCmdCopyImageToBuffer copy;
    PFN_vkCmdBeginRendering draw;
};
NXTEST(a_buffer_that_is_refused) {
    const nvnapp::EachOnItsOwn each_on_its_own;
    using own::Shown;
    using What = RefusingDriver::What;
    for (const char* parts : {"7", "0"}) {
        config_set("gfx", "own_early_parts", parts);
        Rig r;
        const bool made = r.make(NVN_FORMAT_RGBA8_SRGB);
        const auto scene = std::make_shared<own::FrameScene>(*r.scene());
        const auto world = std::make_shared<own::Scene>(*scene->world);
        world->capsules.push_back({});       // as above: three parts before the last one
        scene->world = world;
        std::vector<uint8_t> px;
        const auto frame = [&] {
            const uint32_t n = own::frame_number();
            CHECK(r.frame(scene, &px));
            r.app.finish();
            return own::shown_in(n);
        };
        bool ours = made;
        for (int i = 0; i < 8 && ours; ++i) ours = frame() == Shown::Ours;
        config_set("gfx", "own_early_parts", "3");   // the default again; it is read when the first of them is drawn
        // Not at the edges of the square: the smoothing starts anew after each of them.
        const auto is_ours = [&] { return is(at(px, 48, 40), kSkyLinear) && !is(at(px, 10, 40), kSkyLinear) && !is(at(px, 10, 40), kRed) && is(at(px, 44, 12), kWhite); };
        REQUIRE(ours && is_ours());
        RefusingDriver driver;
        const int most = *parts == '7' ? 4 : 1;      // the buffers of the game's submission. After these comes the present's own
        for (const What what : {What::Begin, What::End, What::Submit})
            for (int in = 1; in <= (what == What::Submit ? most - 1 : most); ++in)
                for (int times = 1; times <= 2; ++times) {
                    if (times == 2 && in == most && what == What::End) continue;   // the second would be the present's
                    driver.what = what;
                    driver.refused = driver.misused = 0;
                    driver.times = times;
                    driver.in = in;
                    const Shown then = frame();
                    CHECK_EQ(driver.refused, times);
                    CHECK_EQ(driver.misused, 0);
                    if (what == What::Submit && times == 1) CHECK(then == Shown::Ours && is_ours());   // taken at the second try
                    else CHECK(then == (what == What::Begin && in == 1 ? Shown::Marked : Shown::Dropped));   // without its first buffer nothing of it was looked at
                    driver.in = 0;
                    for (int i = 0; i < 6; ++i) CHECK(frame() == Shown::Ours);       // more than there are slots
                    if (driver.misused || !is_ours())
                        std::printf("      %s parts, %s %d, %d times: shown %d, used %d times, picture %s\n", parts, what == What::Begin ? "begin" : what == What::End ? "end" : "submit", in,
                                    times, static_cast<int>(then), driver.misused, is_ours() ? "ours" : "other");
                    CHECK(is_ours());
                }
    }
}

// What a dropped submission brought into a texture from memory is brought in by the next one that uses it, though the game has not written it again: the
// first content of a texture, and one that the game wrote over it, also if the same commands then copy something else there. What the card has written
// stays, also if another texture lies over the same memory.
NXTEST(what_a_dropped_submission_brought_in) {
    App app;
    App::Opts o;
    o.width = kW;
    o.height = kH;
    REQUIRE(app.init(o));
    std::vector<std::unique_ptr<nvnapp::Pool>> pools;    // their memory outlives the renderer
    for (const int side : {16, 256}) {
        auto tex = app.make_texture_2d(NVN_FORMAT_RGBA8, side, side);
        auto target = app.make_texture_2d(NVN_FORMAT_RGBA8, side, side);   // first drawn into by commands that never run
        auto cb = app.make_cmdbuf();
        REQUIRE(tex && target && cb);
        const size_t bytes = static_cast<size_t>(side) * side * 4;
        App::Buf out = app.make_buffer(bytes), in = app.make_buffer(bytes);
        const auto write = [&](uint8_t v) {              // the same in every byte: no need to know how a texture lies in memory
            std::memset(tex->memory(), v, tex->size);
            app.api.nvnMemoryPoolFlushMappedRange(tex->pool->obj.get(), static_cast<ptrdiff_t>(tex->offset), tex->size);
        };
        const auto copy = [&](NVNtexture* t, bool out_of_it, bool into_it, const std::function<void(NVNcommandBuffer*)>& first = {}) {
            NVNcommandBuffer* c = cb->obj.get();
            const NVNcopyRegion all = {0, 0, 0, side, side, 1};
            app.api.nvnCommandBufferBeginRecording(c);
            app.api.nvnCommandBufferSetCopyRowStride(c, side * 4);
            if (first) first(c);
            if (out_of_it) app.api.nvnCommandBufferCopyTextureToBuffer(c, t, nullptr, &all, out.address, NVN_COPY_FLAGS_NONE);
            if (into_it) app.api.nvnCommandBufferCopyBufferToTexture(c, in.address, t, nullptr, &all, NVN_COPY_FLAGS_NONE);
            app.end_and_submit(*cb);
            app.finish();
        };
        const auto seen = [&](NVNtexture* t, bool then_into_it = false, const std::function<void(NVNcommandBuffer*)>& first = {}) {   // what is in the texture; -1: not the same everywhere
            std::memset(out.ptr, 0xee, bytes);
            copy(t, true, then_into_it, first);
            return std::all_of(out.ptr, out.ptr + bytes, [&](uint8_t v) { return v == out.ptr[0]; }) ? int{out.ptr[0]} : -1;
        };
        const auto shown = [&] { return seen(tex->obj.get()); };
        const auto dropped = [&](bool then_into_it = false, const std::function<void(NVNcommandBuffer*)>& first = {}) {
            RefusingDriver driver;
            driver.what = RefusingDriver::What::End;
            driver.only_copies = true;
            driver.in = driver.times = 1;
            const int is = seen(tex->obj.get(), then_into_it, first);
            CHECK_EQ(driver.refused, 1);
            CHECK_EQ(is, 0xee);
        };
        write(0x11);
        dropped();
        CHECK_EQ(shown(), 0x11);
        for (const uint8_t v : {0x22, 0x33}) {
            write(v);
            dropped();
            dropped();
            CHECK_EQ(shown(), v);
        }
        std::memset(in.ptr, 0x44, bytes);
        copy(tex->obj.get(), false, true);
        dropped();
        CHECK_EQ(shown(), 0x44);
        write(0x55);
        dropped(true);
        CHECK_EQ(shown(), 0x55);
        const auto next = std::exchange(tex->pool->bump, tex->offset);   // another one over the same memory
        auto twin = app.make_texture_2d(NVN_FORMAT_RGBA8, side, side);
        tex->pool->bump = next;
        REQUIRE(twin && twin->offset == tex->offset);
        CHECK_EQ(seen(twin->obj.get()), 0x55);
        write(0x66);
        dropped(false, [&](NVNcommandBuffer* c) {        // both have looked at what was written
            const NVNcopyRegion all = {0, 0, 0, side, side, 1};
            app.api.nvnCommandBufferCopyTextureToBuffer(c, twin->obj.get(), nullptr, &all, out.address, NVN_COPY_FLAGS_NONE);
        });
        CHECK_EQ(shown(), 0x66);
        copy(tex->obj.get(), false, true);
        CHECK_EQ(seen(twin->obj.get()), 0x44);
        std::memset(target->memory(), 0x77, target->size);
        app.api.nvnMemoryPoolFlushMappedRange(target->pool->obj.get(), static_cast<ptrdiff_t>(target->offset), target->size);
        dropped(false, [&](NVNcommandBuffer* c) {
            const NVNtexture* t = target->obj.get();
            const float white[4] = {1, 1, 1, 1};
            app.api.nvnCommandBufferSetRenderTargets(c, 1, &t, nullptr, nullptr, nullptr);
            app.api.nvnCommandBufferSetScissor(c, 0, 0, side, side);
            app.api.nvnCommandBufferClearColor(c, 0, white, NVN_CLEAR_COLOR_MASK_RGBA);
        });
        CHECK_EQ(seen(target->obj.get()), 0x77);
        // The next use draws over a half of it: the other half has what was there, brought in by commands that ran or by the dropped ones.
        const auto draw_half = [&](NVNcommandBuffer* c, NVNtexture* t) {
            const NVNtexture* to = t;
            const float white[4] = {1, 1, 1, 1};
            app.api.nvnCommandBufferSetRenderTargets(c, 1, &to, nullptr, nullptr, nullptr);
            app.api.nvnCommandBufferSetScissor(c, 0, 0, side / 2, side);
            app.api.nvnCommandBufferClearColor(c, 0, white, NVN_CLEAR_COLOR_MASK_RGBA);
        };
        for (const bool ran : {true, false}) {
            auto painted = app.make_texture_2d(NVN_FORMAT_RGBA8, side, side);
            REQUIRE(painted);
            NVNtexture* p = painted->obj.get();
            std::memset(painted->memory(), 0x21, painted->size);
            app.api.nvnMemoryPoolFlushMappedRange(painted->pool->obj.get(), static_cast<ptrdiff_t>(painted->offset), painted->size);
            if (ran) { CHECK_EQ(seen(p), 0x21); }
            dropped(false, [&](NVNcommandBuffer* c) {
                const NVNcopyRegion all = {0, 0, 0, side, side, 1};
                if (!ran) app.api.nvnCommandBufferCopyTextureToBuffer(c, p, nullptr, &all, out.address, NVN_COPY_FLAGS_NONE);
                draw_half(c, p);
            });
            CHECK_EQ(seen(p, false, [&](NVNcommandBuffer* c) { draw_half(c, p); }), -1);
            for (const int y : {0, side - 1}) {
                const uint8_t* row = out.ptr + static_cast<size_t>(y) * side * 4;
                CHECK_EQ(int{row[0]}, 0xff);
                CHECK_EQ(int{row[side * 2 - 1]}, 0xff);
                CHECK_EQ(int{row[side * 2]}, 0x21);
                CHECK_EQ(int{row[side * 4 - 1]}, 0x21);
            }
        }
        // One in memory that the CPU cannot access starts with nothing in it, and what lies there is not its content after a drop either.
        auto closed = app.make_pool(4u << 20, NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS | NVN_MEMORY_POOL_FLAGS_GPU_CACHED);
        REQUIRE(closed);
        std::memset(closed->base(), 0x5a, closed->size());
        for (const bool used : {false, true}) {              // used: and read by the same commands, which take it for filled then
            auto unread = app.make_texture_2d(NVN_FORMAT_RGBA8, side, side, NVN_TEXTURE_FLAGS_COMPRESSIBLE, 1, false, closed.get());
            REQUIRE(unread);
            dropped(false, [&](NVNcommandBuffer* c) {
                const NVNcopyRegion all = {0, 0, 0, side, side, 1};
                draw_half(c, unread->obj.get());
                if (used) app.api.nvnCommandBufferCopyTextureToBuffer(c, unread->obj.get(), nullptr, &all, out.address, NVN_COPY_FLAGS_NONE);
            });
            CHECK(!nvn::be::gpu::tex_has_content(nvn::be::host_of<nvn::be::Texture>(unread->obj.get())));
            CHECK_EQ(seen(unread->obj.get()), 0);
            app.api.nvnTextureFinalize(unread->obj.get());
        }
        app.finish();
        app.api.nvnMemoryPoolFinalize(closed->obj.get());
        pools.push_back(std::move(closed));
    }
    const auto v = app.validation();
    if (!v.first_error.empty()) std::printf("      first error: %s\n", v.first_error.c_str());
    CHECK_EQ(v.errors, 0ull);
    CHECK_EQ(v.warnings, 0ull);
    app.shutdown();
    for (auto& p : pools) p->mem.release();
}

// A menu that holds the game's last picture draws no scene: ours stays up in the same way, if it was up.
NXTEST(a_picture_that_is_held) {
    using own::Shown;
    Rig r;
    REQUIRE(r.make(NVN_FORMAT_RGBA8_SRGB));
    const auto held = std::make_shared<own::FrameScene>();
    held->held = true;
    std::vector<uint8_t> px, was;
    const auto frame = [&](std::shared_ptr<const own::FrameScene> s) {
        const uint32_t n = own::frame_number();
        CHECK(r.frame(std::move(s), &px));
        r.app.finish();
        return own::shown_in(n);
    };
    const auto the_games = [&] { return is(at(px, 48, 40), kRed) && is(at(px, 10, 40), kRed) && is(at(px, 44, 12), kWhite); };
    CHECK(frame(held) == Shown::Held);               // there is nothing of ours yet
    CHECK(the_games());
    for (int round = 0; round < 2; ++round) {
        for (int i = 0; i < 4; ++i) CHECK(frame(r.scene()) == Shown::Ours);
        was = px;
        CHECK(is(at(was, 48, 40), kSkyLinear) && !is(at(was, 10, 40), kSkyLinear) && is(at(was, 44, 12), kWhite));
        for (int i = 0; i < 12; ++i) {               // longer than the renderer has slots
            CHECK(frame(held) == Shown::Kept);
            const auto live = render_status::live_snapshot();
            CHECK(live.picture == render_status::Picture::Native && *live.why && !live.seen);
            CHECK(px == was);
        }
    }
    CHECK(frame(r.scene()) == Shown::Ours);
    own::interrupted();                      // something else was on the screen in between
    for (int i = 0; i < 2; ++i) CHECK(frame(held) == Shown::Held && the_games());
    CHECK(frame(r.scene()) == Shown::Ours);
    own::set_view(own::View::Game);
    frame(r.scene());
    CHECK(the_games());
    own::set_view(own::View::Own);
    for (int i = 0; i < 3; ++i) CHECK(frame(held) == Shown::Held && the_games());   // the scene that it is of had the game's picture
    CHECK(frame(r.scene()) == Shown::Ours);
    for (int i = 0; i < 3; ++i) frame(nullptr);
    CHECK(frame(held) == Shown::Held && the_games());   // too long ago: another scene can have been there
}

// A scene as it comes to its place when its reading failed: only what the game said of the view.
static std::shared_ptr<own::FrameScene> lost_scene(uint64_t view, bool cut = false, bool anew = false) {
    auto marks = std::make_shared<own::Scene>();
    marks->view_id = view;
    marks->cut = cut;
    marks->anew = anew;
    auto f = std::make_shared<own::FrameScene>();
    f->lost = std::move(marks);
    return f;
}
static std::shared_ptr<const own::FrameScene> seen_by(uint64_t view, const std::shared_ptr<const own::FrameScene>& scene) {
    auto f = std::make_shared<own::FrameScene>(*scene);
    auto w = std::make_shared<own::Scene>(*f->world);
    w->view_id = view;
    f->world = std::move(w);
    return f;
}

// A scene that should have been read and was not: our last picture stands in for it, twice in a row at most and never over a cut or in another view, and the menu on
// it is this frame's. In every other case the game's picture is shown.
NXTEST(our_last_picture_stands_in) {
    using own::Shown;
    constexpr uint64_t kView = 7;
    Rig r;
    REQUIRE(r.make(NVN_FORMAT_RGBA8_SRGB));
    std::vector<uint8_t> px;
    const auto frame = [&](std::shared_ptr<const own::FrameScene> s) {
        const uint32_t n = own::frame_number();
        CHECK(r.frame(std::move(s), &px));
        r.app.finish();
        return own::shown_in(n);
    };
    const auto the_games = [&] { return is(at(px, 60, 40), kRed) && is(at(px, 10, 40), kRed) && is(at(px, r.menu + 4, 12), kWhite); };
    const auto ours = [&] { return is(at(px, 60, 40), kSkyLinear) && !is(at(px, 10, 40), kSkyLinear) && !is(at(px, 10, 40), kRed) && is(at(px, r.menu + 4, 12), kWhite); };
    const auto seen = [&] { return seen_by(kView, r.scene()); };
    const auto again = [&] { for (int i = 0; i < 2; ++i) CHECK(frame(seen()) == Shown::Ours && ours()); };
    CHECK(frame(lost_scene(kView)) == Shown::NotRead && the_games());   // there is nothing of ours yet
    for (int round = 0; round < 2; ++round) {
        again();
        for (int i = 0; i < 2; ++i) {
            r.menu = i ? 24 : 32;            // on the picture that stands in the menu has moved, and where it was is ours
            CHECK(frame(lost_scene(kView)) == Shown::StoodIn && ours());
            CHECK(is(at(px, r.menu + 18, 12), kSkyLinear));
        }
        r.menu = 40;
        for (int i = 0; i < 6; ++i) CHECK(frame(lost_scene(kView)) == Shown::NotRead && the_games());   // and it does not come back
    }
    // One bad read, and the next frame has its own again. So it can be the next time.
    for (int i = 0; i < 4; ++i) {
        CHECK(frame(seen()) == Shown::Ours && ours());
        CHECK(frame(lost_scene(kView)) == Shown::StoodIn && ours());
    }
    // A cut, a new place, marks that could not be read (publish_lost), another view, one that is not known. After any of them the old picture is gone for good.
    for (const auto& s : {lost_scene(kView, true), lost_scene(kView, false, true), lost_scene(0, true), lost_scene(kView + 1), lost_scene(0)}) {
        again();
        CHECK(frame(s) == Shown::NotRead && the_games());
        CHECK(frame(lost_scene(kView)) == Shown::NotRead && the_games());
    }
    // The cut was said by a scene that never came to its place.
    again();
    auto unseen = std::make_shared<own::Scene>();
    unseen->view_id = kView;
    unseen->cut = true;
    own::publish(unseen);
    own::forget_world();
    own::publish_lost(lost_scene(kView)->lost);
    const auto after_it = own::collect();
    REQUIRE(after_it && after_it->lost && !after_it->world);
    CHECK(frame(after_it) == Shown::NotRead && the_games());
    // There is nothing in the scene, and that was read: nothing is missing.
    again();
    auto nothing = std::make_shared<own::FrameScene>();
    nothing->empty = true;
    CHECK(frame(nothing) == Shown::Empty && the_games());
    // Something is in it, but not all of that is known: the game's, too. If all is known it is a scene like any other, as one figure behind a menu.
    auto unsure = std::make_shared<own::FrameScene>();
    unsure->unsure = true;
    CHECK(frame(unsure) == Shown::Unsure && the_games());
    auto alone = std::make_shared<own::FrameScene>(*seen());
    auto view = std::make_shared<own::Scene>(*alone->world);
    view->draws.clear();
    view->instances.clear();
    alone->world = view;
    CHECK(frame(alone) != Shown::Ours && the_games());
    view = std::make_shared<own::Scene>(*view);
    view->open = true;
    alone = std::make_shared<own::FrameScene>(*alone);
    alone->world = view;
    CHECK(frame(alone) == Shown::Ours && is(at(px, 60, 40), kSkyLinear) && is(at(px, 10, 40), kSkyLinear) && is(at(px, r.menu + 4, 12), kWhite));
    CHECK(frame(seen()) == Shown::Ours && ours());
    again();
    CHECK(frame(nothing) == Shown::Empty && the_games());
    CHECK(frame(lost_scene(kView)) == Shown::NotRead && the_games());
    // Something else was on the screen in between, or ours is not wanted, or it was a moment ago.
    again();
    own::interrupted();
    CHECK(frame(lost_scene(kView)) == Shown::NotRead && the_games());
    again();
    for (int i = 0; i < 2; ++i) frame(nullptr);
    CHECK(frame(lost_scene(kView)) == Shown::NotRead && the_games());
    again();
    own::set_view(own::View::Game);
    frame(lost_scene(kView));
    CHECK(the_games());
    own::set_view(own::View::Own);
    CHECK(frame(lost_scene(kView)) == Shown::NotRead && the_games());
    // One present without a graph is enough: nobody knows what it showed. A picture that is held may have one before it.
    const auto between = [&] { CHECK(r.app.present_and_capture(r.app.acquire(), &px)); };
    auto held = std::make_shared<own::FrameScene>();
    held->held = true;
    again();
    between();
    CHECK(frame(lost_scene(kView)) == Shown::NotRead && the_games());
    again();
    between();
    CHECK(frame(held) == Shown::Kept && ours());
    // Ours was shown on one half and is now shown whole, the other way round, and with the game's in between, too short for a frame of it.
    const auto split = [&] { return is(at(px, 10, 4), kSkyLinear) && is(at(px, 60, 40), kRed); };
    own::set_view(own::View::Split);
    CHECK(frame(seen()) == Shown::Ours && split());
    CHECK(frame(lost_scene(kView)) == Shown::StoodIn && split());
    own::set_view(own::View::Own);
    CHECK(frame(lost_scene(kView)) == Shown::NotRead && the_games());
    again();
    own::set_view(own::View::Split);
    CHECK(frame(lost_scene(kView)) == Shown::NotRead && the_games());
    CHECK(frame(seen()) == Shown::Ours && split());
    own::set_view(own::View::Game);
    own::set_view(own::View::Own);
    CHECK(frame(lost_scene(kView)) == Shown::NotRead && the_games());
    // A menu that holds the picture holds the one that stood in.
    again();
    CHECK(frame(lost_scene(kView)) == Shown::StoodIn);
    for (int i = 0; i < 3; ++i) CHECK(frame(held) == Shown::Kept && ours());
}

#ifdef NXRT_TEST_GAME_REGISTER
// The whole way, from the game's memory to the screen: a camera of which the game says "another one" in every frame, and a picture of ours that fails. While the
// camera goes on our last one stands in. Where it leaps nothing of the shot before may stay, though the game says no more than in the frame before.
NXTEST(a_leap_of_a_camera_that_always_says_it_is_another) {
    using own::Shown;
    Rig r;
    REQUIRE(r.make(NVN_FORMAT_RGBA8_SRGB));
    games::ObeliskChamber::own_read::MarkedView v;
    v.said = true;
    std::vector<uint8_t> px;
    bool anew = false;                       // what the graph's start says, before anything is left out
    const auto next = [&](bool fails) {
        const uint32_t n = own::frame_number();
        anew = v.start().anew;
        const auto marks = v.read(n);
        CHECK(marks->lost != nullptr);
        if (!marks->lost) return Shown::Nothing;
        std::shared_ptr<const own::FrameScene> s = marks;
        if (!fails) {                        // the same marks on a scene that was read
            auto whole = std::make_shared<own::FrameScene>(*seen_by(v.id(), r.scene()));
            auto world = std::make_shared<own::Scene>(*whole->world);
            static_cast<own::SceneMarks&>(*world) = *marks->lost;
            whole->world = world;
            whole->order = marks->order;
            s = whole;
        }
        CHECK(r.frame(s, &px));
        r.app.finish();
        return own::shown_in(n);
    };
    const auto the_games = [&] { return is(at(px, 60, 40), kRed) && is(at(px, 10, 40), kRed); };
    const auto ours = [&] { return is(at(px, 60, 40), kSkyLinear) && !is(at(px, 10, 40), kRed); };
    const auto row = [&] { for (int i = 0; i < 3; ++i) CHECK(next(false) == Shown::Ours && ours()); };
    row();
    CHECK(!anew);
    CHECK(next(true) == Shown::StoodIn && ours() && !anew);
    const std::function<void()> leaps[] = {[&] { v.eye[0] += 10; }, [&] { v.roll += 0.5f; }, [&] { v.zoom *= 2; }, [&] { v.camera_there = false; }};
    for (const auto& leap : leaps) {
        row();
        leap();
        CHECK(next(true) == Shown::NotRead && the_games() && anew);
        v.camera_there = true;
    }
    row();
    CHECK(next(true) == Shown::StoodIn && ours() && !anew);
}
#endif

// What comes of the readings of one picture: a world counts more than one that was lost, whichever is first, and one with nothing in it is not lost.
NXTEST(a_lost_scene_is_told_from_an_empty_one) {
    own::FrameScene of_graph, *before = own::scene_of_graph(&of_graph);
    const auto world = [](size_t draws) {
        auto s = std::make_shared<own::Scene>();
        s->draws.resize(draws);
        return s;
    };
    own::publish(world(0));
    CHECK(of_graph.empty && !of_graph.lost);
    CHECK(own::collect() == nullptr && !of_graph.empty);
    auto crowd = world(0);
    crowd->crowds.resize(1);
    own::publish(crowd);                     // people, and nobody knows before what: it is not shown, but something is there
    CHECK(!of_graph.empty && of_graph.unsure);
    own::publish(world(0));                  // another view with nothing does not change that
    CHECK(!of_graph.empty && of_graph.unsure && own::why_none(&of_graph) == own::Shown::Unsure);
    CHECK(own::collect() == nullptr && !of_graph.unsure);
    for (const bool first : {false, true}) {
        if (first) own::publish_lost(world(0));
        own::publish(world(2));
        if (!first) own::publish_lost(world(0));
        own::publish(world(0));
        const auto f = own::collect();
        CHECK(f && f->world && f->world->draws.size() == 2 && !f->lost && !f->empty && !f->unsure);
    }
    own::publish_lost(world(0));
    CHECK(!own::world_waiting());
    const auto f = own::collect();
    CHECK(f && !f->world && f->lost && !of_graph.lost);
    own::scene_of_graph(before);
}

// Whose picture a frame showed, and why.
NXTEST(who_was_shown) {
    using own::Shown;
    Rig r;
    REQUIRE(r.make(NVN_FORMAT_RGBA8_SRGB));
    std::vector<uint8_t> px;
    const auto frame = [&](std::shared_ptr<const own::FrameScene> s, bool finished = true) -> Shown {
        const uint32_t n = own::frame_number();
        CHECK(r.frame(std::move(s), &px, finished));
        r.app.finish();
        CHECK_EQ(own::frame_number(), n + 1);
        return own::shown_in(n);
    };
    CHECK(frame(r.scene()) == Shown::Ours);
    CHECK(frame(nullptr) == Shown::Nothing);         // no Place mark: the game's side would have said why
    CHECK(frame(r.scene(), false) == Shown::NoTarget);
    CHECK(frame(r.scene(kW, kW)) == Shown::OtherShape);
    CHECK(frame(std::make_shared<own::FrameScene>()) == Shown::NotRead);
    CHECK(frame(r.scene()) == Shown::Ours);

    // A place with nothing solid in it, only a see-through thing whose look is not one of ours: the plain sky is not that place.
    auto place = std::make_shared<own::FrameScene>(*r.scene());
    auto open = std::make_shared<own::Scene>(*place->world);
    open->clear_draws = std::exchange(open->draws, {});
    place->world = open;
    for (int i = 0; i < 2; ++i) CHECK(frame(place) == Shown::NotDrawn && is(at(px, 48, 40), kRed) && is(at(px, 10, 40), kRed));
    auto bare = std::make_shared<own::Scene>(*open);
    bare->clear_draws.clear();
    place->world = bare;
    CHECK(frame(place) == Shown::NotDrawn);

    // What counts more stays, whoever comes first, and an old frame's news does not reach the one that has its place now.
    const uint32_t n = own::frame_number() + 1000;
    own::shown(n, Shown::Changed);
    own::shown(n, Shown::Marked);
    CHECK(own::shown_in(n) == Shown::Changed);
    own::shown(n, Shown::Ours);
    CHECK(own::shown_in(n) == Shown::Ours);
    own::shown(n, Shown::Again);             // ... but not what was found before it went in
    CHECK(own::shown_in(n) == Shown::Ours);
    own::shown(n, Shown::Covered);           // what comes after it does
    CHECK(own::shown_in(n) == Shown::Covered);
    own::shown(n - 64, Shown::Ours);
    CHECK(own::shown_in(n) == Shown::Covered && own::shown_in(n - 64) == Shown::Nothing);
    own::shown(n + 64, Shown::No3D);
    CHECK(own::shown_in(n) == Shown::Nothing && own::shown_in(n + 64) == Shown::No3D);
    for (int i = 0; i < static_cast<int>(Shown::Count); ++i) CHECK(std::strcmp(own::shown_name(static_cast<Shown>(i)), "unknown") != 0);

    // The log: a line for each change that lasts, and one every 300 frames, with ours or without.
    std::vector<std::string> lines;
    log_set_sink([](LogLevel, const char* line, void* user) { static_cast<std::vector<std::string>*>(user)->push_back(line); }, &lines);
    uint32_t f = n + 1000;
    const auto run = [&](int frames, Shown what) {
        for (int i = 0; i < frames; ++i, ++f) {
            own::shown(f, what);
            own::count_shown(f);
        }
        return std::exchange(lines, {});
    };
    const auto has = [](const std::vector<std::string>& l, const char* text) { return std::count_if(l.begin(), l.end(), [&](const std::string& s) { return s.find(text) != s.npos; }); };
    own::set_view(own::View::Game);
    run(1, Shown::Nothing);
    CHECK(run(400, Shown::Nothing).empty());         // nobody wants ours
    own::set_view(own::View::Own);
    auto l = run(330, Shown::Changed);
    CHECK_EQ(has(l, "showing: own, but the game's picture is up: the graph changed while it ran"), 1);
    CHECK_EQ(has(l, "ours in 0 of 300 frames, the game's in 300: the graph changed while it ran 300"), 1);
    const auto sum = [&](const std::vector<std::string>& of) {   // of the whole run: the frames of other tests count as well, so only what is added
        unsigned long long missed = 0, scenes = 0;
        for (const std::string& s : of)
            if (const size_t at = s.find("3D scenes since the start: "); at != std::string::npos)
                std::sscanf(s.c_str() + at, "3D scenes since the start: the game's picture in %llu of %llu frames", &missed, &scenes);
        return std::pair(missed, scenes);
    };
    const auto first = sum(l);
    CHECK(first.first >= 300 && first.second >= first.first);
    l = run(290, Shown::Ours);
    CHECK_EQ(has(l, "showing: own, and our picture is up"), 1);
    CHECK_EQ(has(l, "picture is up"), 1);
    l = run(3, Shown::No3D);                         // too short to be told, but counted
    const auto more = run(300, Shown::Ours);
    CHECK_EQ(has(l, "picture is up") + has(more, "picture is up"), 0);
    CHECK_EQ(has(more, "no 3D scene 3"), 1);
    CHECK_EQ(has(more, "3D scenes since the start"), 0);   // not one more was missed: a menu without a scene is none
    run(300, Shown::Empty);
    l = run(300, Shown::Unsure);
    CHECK_EQ(has(l, "a 3D scene without solid things, not read in full"), 3);
    const auto then = sum(run(300, Shown::Ours));
    CHECK_EQ(then.first, first.first + 29 + 300);          // of the first 330 one was begun before ours was wanted, and 29 came after the line
    l = run(3000, Shown::Ours);                            // told again now and then: the last one says how long nothing more was missed
    CHECK(has(l, "3D scenes since the start") == 1 && sum(l) == std::pair(then.first, then.second + 3000));
    run(300, Shown::Ours);
    run(300, Shown::Ours);                   // what is neither ours nor the game's is counted by itself
    run(20, Shown::Black);
    run(2, Shown::Left);
    run(3, Shown::Older);
    run(1, Shown::StoodIn);
    run(20, Shown::Kept);
    CHECK_EQ(has(run(20, Shown::Covered), "but no new picture is up: our kept picture"), 1);
    l = run(300, Shown::Ours);
    CHECK_EQ(has(l, "the game's in 20: the game's scene went over ours 20; no new one in 46: black 20, what the image held before 2, an older picture of ours 3, our last picture stood in 1, our kept picture 20"), 1);
    log_set_sink(nullptr, nullptr);
    own::set_view(own::View::Game);
    while (own::frame_number() < f + 64) own::frame_asked();   // the next test's frames come after the ones made up here
}

// [gfx] own_mark_key: one press gives our picture, the game's next one and the game's once it has settled, says what they are, and ours is back.
NXTEST(a_mark_keeps_both_pictures) {
    namespace fs = std::filesystem;
    Rig r;
    REQUIRE(r.make(NVN_FORMAT_RGBA8_SRGB));
    std::error_code ec;
    const fs::path all = fs::temp_directory_path(ec) / ("own_marks_" + std::to_string(nxrt::os::process_id()));
    fs::remove_all(all, ec);
    struct Into {
        fs::path all;
        ~Into() {
            own::marks_into({});
            std::error_code ec;
            fs::remove_all(all, ec);
        }
    } into{all};
    own::marks_into(all);
    const auto marks = [&] {
        std::vector<fs::path> l;
        for (const auto& e : fs::directory_iterator(all, ec)) l.push_back(e.path());
        std::sort(l.begin(), l.end());
        return l;
    };
    const auto words = [](const fs::path& mark) {
        std::ifstream f(mark / "mark.txt", std::ios::binary);
        std::stringstream s;
        s << f.rdbuf();
        return s.str();
    };
    // The colour where there is no square, and the menu on it. The square is only in ours.
    const auto shows = [&](const fs::path& png, const uint8_t (&c)[3]) {
        std::vector<uint8_t> px;
        uint32_t w = 0, h = 0;
        return gfx::load_png_rgba(png.string(), &px, &w, &h) && w == kW && h == kH && is(at(px, 48, 40), c) && is(at(px, 10, 40), kRed) == is(c, kRed) && is(at(px, 45, 12), kWhite);
    };
    const auto frames = [&](int n, bool scene = true) { for (int i = 0; i < n; ++i) CHECK(r.frame(scene ? r.scene() : nullptr, nullptr)); };

    frames(2);
    CHECK(!own::marking() && marks().empty());
    own::mark_pressed();
    CHECK(own::marking());
    frames(2);                               // ours, and from the next one on the game's
    CHECK(own::view() == own::View::Game);
    own::mark_pressed();                     // twice: still one mark
    frames(own::kMarkSettles + 1);
    CHECK(!own::marking() && own::view() == own::View::Own);
    gfx::wait_screenshot_writes();
    REQUIRE(marks().size() == 1);
    const fs::path first = marks()[0];
    CHECK(shows(first / "ours.png", kSkyLinear));
    CHECK(shows(first / "game.png", kRed) && shows(first / "game_later.png", kRed));
    std::string s = words(first);
    CHECK(s.starts_with("mark 1, ") && s.find("ours.png") < s.find("game.png") && s.find("game.png") < s.find("game_later.png"));
    CHECK(s.find("picture 64 x 48") != s.npos && s.find("our scene 128 x 96") != s.npos && s.find("graphics_scale") != s.npos);

    // Ours is left out: the game's picture alone, and why.
    std::vector<uint8_t> px;
    CHECK(r.frame(r.scene(), &px) && is(at(px, 48, 40), kSkyLinear));
    own::mark_pressed();
    CHECK(r.frame(nullptr, nullptr));
    own::Scene seen;                         // from 1 2 3 along x, a right angle from top to bottom, with a jitter
    seen.width = 640;
    seen.height = 360;
    const float rows[16] = {0.1f, 0, -0.5625f, 1.5875f, 0.2f, 1, 0, -2.2f, 0, 0, 0, 0.1f, 1, 0, 0, -1};
    std::copy(std::begin(rows), std::end(rows), seen.view_projection);
    own::mark_scene(seen);
    CHECK(r.frame(r.scene(kW, kW), nullptr));   // of another shape. It is seen too, but its camera is no camera
    own::mark_pressed();
    CHECK(r.frame(nullptr, nullptr));
    own::mark_scene(seen);
    CHECK(r.frame(nullptr, nullptr));
    CHECK(!own::marking() && own::view() == own::View::Own);
    gfx::wait_screenshot_writes();
    REQUIRE(marks().size() == 3);
    CHECK(shows(marks()[1] / "game.png", kRed) && shows(marks()[2] / "game.png", kRed) && !fs::exists(marks()[1] / "ours.png"));
    CHECK(words(marks()[1]).find("ours was not shown: another shape") != std::string::npos);
    s = words(marks()[2]);
    CHECK(s.find("ours was not shown: no render graph ran") != s.npos && s.find("there\n  not known\n") != s.npos);
    CHECK(s.find("camera at 1.000 2.000 3.000, looks to 1.0000 0.0000 0.0000, 90.00 degrees") != s.npos);

    // Frames that the renderer cannot begin take no picture and no step: what is asked for would go to the next one that begins, whatever that shows.
    own::where.store([] { return std::vector<std::string>{"a/place", "its/other part"}; });
    const struct Nowhere { ~Nowhere() { own::where.store(nullptr); } } nowhere;
    const auto lost = [&] {
        REQUIRE(r.app.rend->resize_headless(0, 0));
        const own::View view = own::view();
        frames(3);
        CHECK(own::marking() && own::view() == view);
        REQUIRE(r.app.rend->resize_headless(kW, kH));
    };
    own::mark_pressed();
    frames(1);
    lost();
    frames(1);                               // ours.png
    CHECK(own::view() == own::View::Game);
    lost();
    frames(own::kMarkSettles);               // game.png, and all but the last until game_later.png
    CHECK(own::marking());
    lost();
    frames(1);
    CHECK(!own::marking() && own::view() == own::View::Own);
    gfx::wait_screenshot_writes();
    REQUIRE(marks().size() == 4);
    CHECK(shows(marks()[3] / "ours.png", kSkyLinear) && shows(marks()[3] / "game.png", kRed) && shows(marks()[3] / "game_later.png", kRed));
    CHECK(words(marks()[3]).find("\n  a/place\n  its/other part\n") != std::string::npos);

    // The game holds its last picture from the one after ours on. What it holds is its own, and the text says so.
    const auto held = std::make_shared<own::FrameScene>();
    held->held = true;
    own::mark_pressed();
    frames(2);
    CHECK(own::view() == own::View::Game);
    for (uint32_t i = 0; i <= own::kMarkSettles; ++i) CHECK(own::marking() && r.frame(held, nullptr));
    CHECK(!own::marking() && own::view() == own::View::Own);
    gfx::wait_screenshot_writes();
    REQUIRE(marks().size() == 5);
    CHECK(shows(marks()[4] / "ours.png", kSkyLinear) && shows(marks()[4] / "game.png", kRed) && shows(marks()[4] / "game_later.png", kRed));
    s = words(marks()[4]);
    CHECK(s.find("the game's, as it kept it") != s.npos && s.find("settled") == s.npos);
    frames(1);

    // The game leaves its scene before the settled picture: a load.
    own::mark_pressed();
    frames(5);
    frames(own::kMarkSettles - 2, false);
    CHECK(!own::marking());
    gfx::wait_screenshot_writes();
    REQUIRE(marks().size() == 6);
    s = words(marks()[5]);
    const size_t at_game = s.find("game.png"), at_later = s.find("game_later.png"), at_none = s.find("it has no 3D scene");
    CHECK(at_game != s.npos && at_later != s.npos && at_none != s.npos && at_none > at_later);
    frames(2);

    // Pressed while both hold it: ours is the kept one, and then comes the game's.
    CHECK(r.frame(held, nullptr));
    own::mark_pressed();
    for (uint32_t i = 0; i < own::kMarkSettles + 3; ++i) CHECK(own::marking() && r.frame(held, nullptr));
    CHECK(!own::marking() && own::view() == own::View::Own);
    gfx::wait_screenshot_writes();
    REQUIRE(marks().size() == 7);
    s = words(marks()[6]);
    CHECK(shows(marks()[6] / "ours.png", kSkyLinear) && shows(marks()[6] / "game.png", kRed) && s.find("our kept picture") != s.npos && s.find("as it kept it") != s.npos);
    frames(1);

    // Somebody changes the view in between: it stays as they want it, and the pictures so far are kept.
    own::mark_pressed();
    frames(2);
    own::set_view(own::View::Split);
    frames(1);
    CHECK(!own::marking() && own::view() == own::View::Split);
    own::mark_pressed();                     // half of each is no beginning
    CHECK(!own::marking());
    own::set_view(own::View::Own);
    frames(1);
    gfx::wait_screenshot_writes();
    REQUIRE(marks().size() == 8);
    CHECK(shows(marks()[7] / "ours.png", kSkyLinear) && words(marks()[7]).find("the view was changed") != std::string::npos);
}

// Two scenes in one presented frame: the first gets our picture, the second keeps the game's. No wait for a submission that is not made yet.
NXTEST(more_scenes_than_presents) {
    Rig r;
    REQUIRE(r.make(NVN_FORMAT_RGBA8_SRGB));
    auto& api = r.app.api;
    for (int i = 0; i < 12; ++i) {
        NVNcommandBuffer* c = r.cb->obj.get();
        api.nvnCommandBufferBeginRecording(c);
        NVNtexture* t[] = {r.target->obj.get()};
        api.nvnCommandBufferSetRenderTargets(c, 1, t, nullptr, nullptr, nullptr);
        const auto graph = own::new_graph_frame();
        CHECK(own::put_mark(r.command(), own::Mark::Finished, graph) && own::put_mark(r.command(), own::Mark::Place, graph, r.scene()));
        r.app.end_and_submit(*r.cb);
        r.app.finish();
    }
    std::vector<uint8_t> px;
    REQUIRE(r.frame(nullptr, &px));
    REQUIRE(r.frame(r.scene(), &px));
    CHECK(is(at(px, 48, 40), kSkyLinear));
}

// What a graph without an end leaves behind is not the next one's world.
NXTEST(an_old_world_is_forgotten) {
    auto s = std::make_shared<own::Scene>();
    s->draws.resize(1);
    own::publish(s, nullptr, std::make_shared<own::Light>(), std::make_shared<own::Effects>());
    own::forget_world();
    own::publish(std::shared_ptr<const own::Scene>(s));
    const auto f = own::collect();
    REQUIRE(f != nullptr);
    CHECK(f->world == s && f->light == nullptr && f->effects == nullptr);
    own::publish(s);
    own::forget_world();
    CHECK(own::collect() == nullptr);
    own::publish(std::make_shared<own::Scene>(), std::make_shared<own::Characters>());   // people with nothing behind them
    CHECK(own::collect() == nullptr);
    auto open = std::make_shared<own::Scene>();
    open->clear_draws.resize(1);
    own::publish(open);
    CHECK(own::collect() != nullptr);
}

// Two graphs on one thread and one on another: each has the scene that was read while it was recorded.
NXTEST(a_scene_belongs_to_its_graph) {
    const auto world = [](size_t draws) {
        auto s = std::make_shared<own::Scene>();
        s->draws.resize(draws);
        return s;
    };
    own::FrameScene outer, inner;
    CHECK(own::scene_of_graph(&outer) == nullptr);
    own::publish(world(2), nullptr, nullptr, std::make_shared<own::Effects>());
    CHECK(own::scene_of_graph(&inner) == &outer);
    CHECK(!own::world_waiting());
    own::publish(world(3));
    std::thread([&] {
        CHECK(!own::world_waiting());        // neither of the two is this thread's
        own::publish(world(5));
        own::forget_world();
    }).join();
    auto f = own::collect();
    REQUIRE(f != nullptr);
    CHECK(f->world->draws.size() == 3 && !f->effects);
    CHECK(own::scene_of_graph(&outer) == &inner);
    f = own::collect();
    REQUIRE(f != nullptr);
    CHECK(f->world->draws.size() == 2 && f->effects);
    CHECK(own::collect() == nullptr);
    CHECK(own::scene_of_graph(nullptr) == &outer);
}

namespace {
PFN_vkCreateImageView real_image_view;
bool fail_view;
VkResult VKAPI_CALL refuse_image_view(VkDevice device, const VkImageViewCreateInfo* info, const VkAllocationCallbacks* alloc, VkImageView* view) {
    if (fail_view) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    const VkResult r = real_image_view(device, info, alloc, view);
    if (r == VK_SUCCESS) test::t_until_no_memory = 0;   // the live map's next node
    return r;
}
}  // namespace

NXTEST(an_image_that_cannot_be_handed_over) {
    gfx::DeviceDesc dd;
    dd.validation = dd.headless = 1;
    std::string err;
    auto dev = gfx::Device::create(dd, &err);
    REQUIRE(dev != nullptr);
    gfx::ImageDesc desc;
    desc.name = "own test image";
    const auto gauges = [&] {
        return std::array<int64_t, 4>{vk_gauge_images().get(), vk_gauge_image_bytes().get(), vk_gauge_image_views().get(),
                                      static_cast<int64_t>(dev->memory_stats().allocations)};
    };
    const auto before = gauges();
    gfx::VideoBlockStats blocks;
    dev->block_stats(&blocks);
    const auto live = blocks.allocs;
    for (bool view : {true, false}) {
        gfx::Image img;
        const auto refusals = dev->memory_refusals();
        fail_view = view;
        real_image_view = std::exchange(vkCreateImageView, refuse_image_view);
        const VkResult r = dev->create_image(desc, &img, &err);
        test::t_until_no_memory = -1;
        vkCreateImageView = real_image_view;
        CHECK_EQ(r, view ? VK_ERROR_OUT_OF_DEVICE_MEMORY : VK_ERROR_OUT_OF_HOST_MEMORY);
        CHECK(!img && !img.view && !img.allocation);
        CHECK_EQ(dev->memory_refusals(), refusals + 1);
        CHECK(gauges() == before);
        dev->block_stats(&blocks);
        CHECK_EQ(blocks.allocs, live);
    }
    gfx::Image img;
    REQUIRE(dev->create_image(desc, &img, &err) == VK_SUCCESS);
    dev->destroy_image(img);
    CHECK(gauges() == before);
}

NXTEST(a_texture_slot_after_a_failed_write_list) {
    gfx::DeviceDesc dd;
    dd.validation = dd.headless = 1;
    auto dev = gfx::Device::create(dd);
    REQUIRE(dev != nullptr);
    own::Retired retired;
    own::Shared shared;
    shared.dev = dev.get();
    shared.retired = &retired;
    own::Textures table;
    REQUIRE(table.init(shared));
    own::Context c;
    static VkDescriptorImageInfo gap;
    gap = table.gap();
    c.texture = [](uint64_t) { return own::Picture{gap.imageView, gap.sampler}; };
    c.number = 1;
    table.prepare(c);
    CHECK(table.finish(c));   // one write, for the buffer
    const auto ask = [&] {
        ++c.number;
        table.prepare(c);
        CHECK(table.texture(c, 1));
        CHECK(table.texture(c, 2));
    };
    ask();
    bool threw = false;
    test::t_until_no_memory = 1;   // room for the images, then none for the writes
    try {
        (void)table.finish(c);
    } catch (const std::bad_alloc&) {
        threw = true;
    }
    test::t_until_no_memory = -1;
    CHECK(threw);
    static PFN_vkUpdateDescriptorSets update;
    static uint32_t written;
    update = std::exchange(vkUpdateDescriptorSets, +[](VkDevice d, uint32_t n, const VkWriteDescriptorSet* w, uint32_t m, const VkCopyDescriptorSet* copies) {
        written += n;
        update(d, n, w, m, copies);
    });
    for (uint32_t expected : {2u, 0u}) {
        ask();
        written = 0;
        CHECK(table.finish(c));
        CHECK_EQ(written, expected);
    }
    vkUpdateDescriptorSets = update;
    table.shutdown(shared);
    retired.all(*dev);
    CHECK_EQ(dev->validation_stats().errors, 0u);
}

// The values that go into a linear target, and into the HDR one.
NXTEST(values_in_a_float_target) {
    gfxtest::SdrOutput sdr;
    gfx::DeviceDesc dd;
    dd.validation = 1;
    dd.headless = 1;
    std::string err;
    auto dev = gfx::Device::create(dd, &err);
    REQUIRE(dev != nullptr);
    gfx::RendererDesc rd;
    rd.headless_width = kW;
    rd.headless_height = kH;
    auto rend = gfx::Renderer::create(*dev, rd, &err);
    REQUIRE(rend != nullptr);
    nvn::be::PresentPass pass;
    REQUIRE(pass.init(*dev, rend->format()));
    own::Place place;
    REQUIRE(place.init(dev->device(), 6));
    gfx::Image picture, target;
    gfx::ImageDesc id;
    id.width = kW;
    id.height = kH;
    id.format = VK_FORMAT_R16G16B16A16_SFLOAT;
    id.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    REQUIRE(dev->create_image(id, &picture, &err) == VK_SUCCESS);
    id.format = VK_FORMAT_R16G16B16A16_SFLOAT;
    id.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    REQUIRE(dev->create_image(id, &target, &err) == VK_SUCCESS);
    struct Case { float in[3]; bool hdr; float gain; uint8_t out[3]; bool linear = false, wide = false; };
    // 188 is half the light in sRGB. Pure red has 0.6274, 0.0691 and 0.0164 in BT.2020 (BT.2087).
    const Case cases[] = {{{188 / 255.0f, 1, 0}, false, 1.0f, {128, 255, 0}}, {{1, 1, 1}, true, 0.5f, {128, 128, 128}}, {{1, 0, 0}, true, 1.0f, {160, 18, 4}},
                          {{0.5f, 2, 3}, false, 0.25f, {32, 128, 191}, true},    // linear, with light above paper white
                          {{0.2f, 0.9f, 0.02f}, true, 1.0f, {51, 230, 5}, true, true},                      // it is in BT.2020 already
                          {{0.6274f, 0.0691f, 0.0164f}, false, 1.0f, {255, 0, 0}, true, true}};            // and has to leave it again
    for (uint32_t n = 0; n < std::size(cases); ++n) {
        gfx::FrameInfo fi;
        REQUIRE(rend->begin_frame(&fi));
        std::vector<uint8_t> px;
        uint32_t w = 0, h = 0;
        rend->capture_next_frame(&px, &w, &h);
        constexpr auto kAll = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        constexpr auto kRw = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        const auto move = [&](const gfx::Image& i, VkImageLayout from, VkImageLayout to) {
            own::image_barrier(fi.cmd, i.image, VK_IMAGE_ASPECT_COLOR_BIT, from, to, kAll, kRw, kAll, kRw);
        };
        move(picture, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkClearColorValue v = {{cases[n].in[0], cases[n].in[1], cases[n].in[2], 1}};
        const VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(fi.cmd, picture.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &v, 1, &all);
        move(picture, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        move(target, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
        CHECK(place.record(fi.cmd, n, picture.view, {target.view, VK_FORMAT_R16G16B16A16_SFLOAT, {kW, kH}, kW, cases[n].hdr, cases[n].gain, cases[n].linear, cases[n].wide}));
        move(target, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        pass.record(fi.cmd, fi.view, fi.extent, target.view, {kW, kH}, nullptr, false);
        rend->end_frame();
        rend->wait_idle();
        REQUIRE(px.size() == size_t{kW} * kH * 4);
        std::printf("    %d %d %d\n", at(px, 20, 20)[0], at(px, 20, 20)[1], at(px, 20, 20)[2]);
        CHECK(is(at(px, 20, 20), cases[n].out));
    }
    place.shutdown();
    pass.shutdown();
    dev->destroy_image(picture);
    dev->destroy_image(target);
    rend.reset();
    CHECK_EQ(dev->validation_stats().errors, 0ull);
}

// Highlights are kept where the target and the output can take them.
NXTEST(the_form_our_picture_is_asked_for) {
    using Encoding = own::Output::Encoding;
    const extras::HdrState before = extras::hdr_state();
    const extras::Settings settings = extras::settings();
    const auto extended = [&](bool on) {     // [hdr] gt_tonemap
        extras::Settings now = settings;
        now.hdr.gt_tonemap = on;
        extras::set_settings(now);
    };
    constexpr VkFormat kFloat = VK_FORMAT_B10G11R11_UFLOAT_PACK32;
    own::FrameScene s;
    auto e = std::make_shared<own::Effects>();
    e->tone.white = 1.5f;
    e->tone.peak = 6.0f;
    s.effects = e;
    extras::HdrState h;
    h.peak_ratio = 4.0f;
    extras::hdr_set_state(h);
    CHECK(nvn::be::gpu::own_output(kFloat, &s).encoding == Encoding::Srgb);
    h.scene_hdr = true;                      // the runtime's HDR: 1.0 is paper white
    extras::hdr_set_state(h);
    extended(false);                         // the game's curve ends at its white then, and so does ours
    own::Output out = nvn::be::gpu::own_output(kFloat, &s);
    CHECK(out.encoding == Encoding::Linear && out.peak == 0.0f && out.gain == 1.0f && !out.wide);
    extended(true);
    out = nvn::be::gpu::own_output(kFloat, &s);
    CHECK(out.encoding == Encoding::Linear && out.peak == 4.0f && out.gain == 1.0f && !out.wide);
    h.peak_ratio = 1.0f;                     // a display without room above paper white: there is nothing to extend
    extras::hdr_set_state(h);
    CHECK(nvn::be::gpu::own_output(kFloat, &s).peak == 0.0f);
    h.peak_ratio = 4.0f;
    extended(false);
    CHECK(nvn::be::gpu::own_output(VK_FORMAT_R8G8B8A8_SRGB, &s).encoding == Encoding::Srgb);
    h.scene_hdr = false;
    h.game_pq = true;                        // the game's: 1.0 is less than paper white
    extras::hdr_set_state(h);
    CHECK(nvn::be::gpu::own_output(kFloat, &s).encoding == Encoding::Srgb);  // queued before the format change
    e->tone.native_hdr = true;
    out = nvn::be::gpu::own_output(kFloat, &s);
    CHECK(out.encoding == Encoding::Linear && out.peak == 6.0f && out.gain == 1.5f && out.wide);
    CHECK(nvn::be::gpu::own_output(kFloat, nullptr).encoding == Encoding::Linear);
    extras::hdr_set_state(before);
    extras::set_settings(settings);
}

// ---- [gfx] own_renderer_only: the game's scene is left out ------------------------------------------------------------------------------
namespace {
using nvn::be::gpu::own_skipped;

struct Only : Rig {
    App::Buf from, to, report, texels;
    std::unique_ptr<nvnapp::Tex> layered;       // 8 x 8, RGBA8, three layers

    bool make_layered() {
        auto& api = app.api;
        texels = app.make_buffer(4096);
        layered = std::make_unique<nvnapp::Tex>();
        layered->obj = std::make_unique<NVNtexture>();
        std::memset(layered->obj.get(), 0, sizeof(NVNtexture));
        NVNtextureBuilder b;
        api.nvnTextureBuilderSetDevice(&b, app.device.get());
        api.nvnTextureBuilderSetDefaults(&b);
        api.nvnTextureBuilderSetTarget(&b, NVN_TEXTURE_TARGET_2D_ARRAY);
        api.nvnTextureBuilderSetSize3D(&b, 8, 8, 3);
        api.nvnTextureBuilderSetFormat(&b, NVN_FORMAT_RGBA8);
        const size_t size = api.nvnTextureBuilderGetStorageSize(&b), align = api.nvnTextureBuilderGetStorageAlignment(&b);
        layered->pool = app.pool_main.get();
        layered->offset = layered->pool->take(size, std::max<size_t>(align, 256));
        layered->size = size;
        api.nvnTextureBuilderSetStorage(&b, layered->pool->obj.get(), static_cast<ptrdiff_t>(layered->offset));
        return texels.ptr && api.nvnTextureInitialize(layered->obj.get(), &b);
    }
    std::unique_ptr<App::CmdBuf> inner;
    std::vector<uint8_t> px;
    nvn::be::gpu::OwnSkipped did;            // of the last frame
    uint32_t copied = 0;                     // what the scene pass's buffer copy and its report left in memory
    uint64_t samples = 0;

    struct Upload { ptrdiff_t row = 0, image = 0, written = 0; };   // the strides, and where the work may write
    struct How {
        std::function<void()> apart;          // the scene is read by the reading thread, by this
        bool read = true, end = true, finished = true, place = true, foreign = false, calls = false;
        bool closed = true;                  // the graph's recording is over before it is submitted
        bool refused = false;                // ... and by then it was not to be ours
        bool lost = false;                   // our mark is in a recording that the game never submits
        bool dispatch = false;               // work that may write the buffer that is copied
        bool from_picture = false;           // a copy out of the picture that the pass makes
        const Upload* upload = nullptr;      // a copy out of a buffer into a layered texture, and work that may write into that buffer
        bool report_later = false;           // the count that the pass starts is reported after it
        std::shared_ptr<own::GraphFrame> queued;   // its graph began earlier
        bool not_called = false;             // the game's side left its passes out: what is recorded here is not marked as the scene's
        bool late = false;                   // ... and the mark that says so comes after the end
        bool only_draws = false;             // nothing in the pass but settings and a clear
        bool clear = true;                   // the pass clears to red
        own::PassHabit* habit = nullptr;
        bool no_layer = false;               // the scene goes into a layer that its target does not have, and only the menu into the target
        bool thrown = false;                 // its submission never runs
        bool behind = false;                 // the game is a frame further when the render thread comes to it
        bool forbidden = false;              // ground runs that hides something, and nobody had foreseen it
        nvn::be::DlssEval* upscale = nullptr;   // the pass runs the game's upscaler
        int nest = 0;                        // recordings that call each other around this one
        int draws = 0;
        int again = -1;                      // the recording runs a second time, in this view
        NVNcommandHandle other = 0;          // ... or this one, that ran in an earlier frame
        bool keep_scene = false;            // record it without skip marks when the ground must be hidden
        uint32_t cover_frames = 0;
        bool withhold = false;              // no new window picture is safe
    };
    nvn::be::gpu::OwnSkipped did_again;      // of the second time
    bool alone = false, alone_again = false;   // frame generation may take our depth and motion, after each time
    std::vector<std::unique_ptr<App::CmdBuf>> around;

    bool begin(int format = NVN_FORMAT_RGBA8, bool only = true) {
        if (!make(format, only)) return false;
        const uint32_t zero[4] = {};
        from = app.make_buffer(16, zero);
        to = app.make_buffer(16, zero);
        report = app.make_buffer(256);
        inner = app.make_cmdbuf();
        return inner != nullptr;
    }

    // A frame whose scene pass clears to red, copies a buffer, counts samples and sets the scissor and the target that the menu then counts on.
    bool frame(std::shared_ptr<const own::FrameScene> s, const How& how) {
        auto& api = app.api;
        static uint32_t number = 100;
        std::memcpy(from.ptr, &++number, 4);
        std::memset(report.ptr, 0xff, 8);
        std::memset(static_cast<uint8_t*>(report.ptr) + 64, 0, 4);
        const float red[4] = {1, 0, 0, 1}, white[4] = {1, 1, 1, 1};
        NVNcommandHandle called = 0;
        if (how.calls) {
            NVNcommandBuffer* in = inner->obj.get();
            api.nvnCommandBufferBeginRecording(in);
            api.nvnCommandBufferSetScissor(in, 0, 0, 5, 5);   // the scene pass sets another one after it
            api.nvnCommandBufferClearColor(in, 0, red, NVN_CLEAR_COLOR_MASK_RGBA);
            called = api.nvnCommandBufferEndRecording(in);
        }
        NVNcommandBuffer* c = cb->obj.get();
        const int idx = app.acquire();
        api.nvnCommandBufferBeginRecording(c);
        api.nvnCommandBufferSetTexturePool(c, app.tex_pool.get());
        api.nvnCommandBufferSetSamplerPool(c, app.smp_pool.get());
        const auto graph = how.queued ? how.queued : own::new_graph_frame();
        if (how.apart) {
            const auto reading = own::start_reading([f = how.apart](own::Reading&) { f(); });
            own::scene_promised(*graph, reading);
            s = std::shared_ptr<const own::FrameScene>(reading, &reading->scene);
        } else if (how.read) {
            own::scene_read(*graph);
        }
        if (!how.keep_scene && !how.late) CHECK(own::put_mark(command(), how.not_called ? own::Mark::NotCalled : own::Mark::SceneBegin, graph, nullptr, how.habit));
        NVNtexture* t[] = {target->obj.get()};
        NVNtextureView view;
        api.nvnTextureViewSetDefaults(&view);
        api.nvnTextureViewSetLayers(&view, 2, 1);
        const NVNtextureView* views[] = {&view};
        api.nvnCommandBufferSetRenderTargets(c, 1, t, how.no_layer ? views : nullptr, nullptr, nullptr);
        api.nvnCommandBufferSetViewport(c, 0, 0, kW, kH);
        api.nvnCommandBufferSetScissor(c, 0, 0, kW, kH);
        if (!how.only_draws) api.nvnCommandBufferResetCounter(c, NVN_COUNTER_TYPE_SAMPLES_PASSED);
        if (how.clear) api.nvnCommandBufferClearColor(c, 0, red, NVN_CLEAR_COLOR_MASK_RGBA);
        if (how.upscale) {
            nvn::be::CmdList& list = *nvn::be::graph_recording::current<nvn::be::CommandBuffer>(command())->rec;
            list.hold(how.upscale);
            list.emit(nvn::be::Op::EvaluateDlss, nvn::be::P_EvaluateDlss{how.upscale});
        }
        if (how.dispatch) {
            api.nvnCommandBufferBindStorageBuffer(c, NVN_SHADER_STAGE_COMPUTE, 0, from.address, 16);
            api.nvnCommandBufferDispatchCompute(c, 1, 1, 1);
        }
        if (how.upload) {
            api.nvnCommandBufferBindStorageBuffer(c, NVN_SHADER_STAGE_COMPUTE, 0, texels.address + how.upload->written, 16);
            api.nvnCommandBufferDispatchCompute(c, 1, 1, 1);
            api.nvnCommandBufferSetCopyRowStride(c, how.upload->row);
            api.nvnCommandBufferSetCopyImageStride(c, how.upload->image);
            api.nvnCommandBufferCopyBufferToTexture(c, texels.address, layered->obj.get(), nullptr, nullptr, 0);
            api.nvnCommandBufferSetCopyRowStride(c, 0);
            api.nvnCommandBufferSetCopyImageStride(c, 0);
            api.nvnCommandBufferBindStorageBuffer(c, NVN_SHADER_STAGE_COMPUTE, 0, report.address + 128, 16);   // the next pass does not find it bound
        }
        if (how.from_picture) {
            const NVNcopyRegion one = {0, 0, 0, 1, 1, 1};
            api.nvnCommandBufferCopyTextureToBuffer(c, target->obj.get(), nullptr, &one, report.address + 64, 0);
        }
        for (int i = 0; i < how.draws; ++i) {
            api.nvnCommandBufferBindUniformBuffer(c, NVN_SHADER_STAGE_VERTEX, i % 4, from.address, 16);
            api.nvnCommandBufferBindVertexBuffer(c, 0, mesh.address, mesh.size);
            api.nvnCommandBufferDrawArrays(c, NVN_DRAW_PRIMITIVE_TRIANGLES, 0, 3);
        }
        if (how.calls) api.nvnCommandBufferCallCommands(c, 1, &called);
        if (!how.only_draws) api.nvnCommandBufferCopyBufferToBuffer(c, from.address, to.address, 16, 0);
        if (!how.report_later && !how.only_draws) api.nvnCommandBufferReportCounter(c, NVN_COUNTER_TYPE_SAMPLES_PASSED, report.address);
        api.nvnCommandBufferSetScissor(c, 40, 8, 16, 8);
        if (how.foreign) CHECK(own::put_mark(command(), own::Mark::Finished, graph));   // something that is not known inside a scene pass
        if (!how.keep_scene && how.end && !how.not_called) CHECK(own::put_mark(command(), own::Mark::SceneEnd, graph));
        if (how.only_draws) api.nvnCommandBufferCopyBufferToBuffer(c, from.address, to.address, 16, 0);
        if (how.report_later) api.nvnCommandBufferReportCounter(c, NVN_COUNTER_TYPE_SAMPLES_PASSED, report.address);
        if (how.finished) CHECK(own::put_mark(command(), own::Mark::Finished, graph));
        if (how.lost) {
            api.nvnCommandBufferBeginRecording(inner->obj.get());
            CHECK(own::put_mark(reinterpret_cast<uint64_t>(inner->obj.get()), own::Mark::Place, graph, s));
            api.nvnCommandBufferEndRecording(inner->obj.get());
        } else if (how.place) {
            CHECK(own::put_mark(command(), own::Mark::Place, graph, s));
        }
        if (how.late) CHECK(own::put_mark(command(), own::Mark::NotCalled, graph));
        if (how.closed) own::graph_recorded(*graph, how.cover_frames);
        if (how.refused) own::refuse(*graph);
        if (how.forbidden) own::forbid(*graph);
        if (how.no_layer) {
            api.nvnCommandBufferSetRenderTargets(c, 1, t, nullptr, nullptr, nullptr);
            api.nvnCommandBufferSetScissor(c, 0, 0, kW, kH);
            api.nvnCommandBufferClearColor(c, 0, red, NVN_CLEAR_COLOR_MASK_RGBA);
            api.nvnCommandBufferSetScissor(c, 40, 8, 16, 8);
        }
        api.nvnCommandBufferClearColor(c, 0, white, NVN_CLEAR_COLOR_MASK_RGBA);
        const NVNcopyRegion all = {0, 0, 0, kW, kH, 1};
        api.nvnCommandBufferCopyTextureToTexture(c, target->obj.get(), nullptr, &all, app.window_textures[idx]->obj.get(), nullptr, &all, 0);
        app.finish();
        own_skipped() = {};                  // the render thread is idle
        NVNcommandHandle h = api.nvnCommandBufferEndRecording(c);
        while (static_cast<int>(around.size()) < how.nest) around.push_back(app.make_cmdbuf());
        for (int i = 0; i < how.nest; ++i) {
            NVNcommandBuffer* outer = around[i]->obj.get();
            api.nvnCommandBufferBeginRecording(outer);
            api.nvnCommandBufferCallCommands(outer, 1, &h);
            h = api.nvnCommandBufferEndRecording(outer);
        }
        if (how.behind) own::frame_asked();
        api.nvnQueueSubmitCommands(app.queue.get(), 1, &h);
        app.finish();
        did = own_skipped();
        alone = alone_again = nvn::be::gpu::own_alone();
        if (how.again >= 0) {
            own::set_view(static_cast<own::View>(how.again));
            own_skipped() = {};
            api.nvnQueueSubmitCommands(app.queue.get(), 1, how.other ? &how.other : &h);
            app.finish();
            did_again = own_skipped();
            alone_again = nvn::be::gpu::own_alone();
        }
        if (how.withhold) {
            const auto frames = app.rend->stats().frames;
            api.nvnQueuePresentTexture(app.queue.get(), app.window.get(), idx);
            app.finish();
            return frames == app.rend->stats().frames;
        }
        const bool ok = app.present_and_capture(idx, &px);
        if (how.thrown) return true;         // the window shows what was there
        std::memcpy(&copied, to.ptr, 4);
        std::memcpy(&samples, report.ptr, 8);
        CHECK_EQ(copied, number);            // whatever is left out, what a pass copies for others arrives
        CHECK(!ok || is(at(px, 44, 12), kWhite));   // the menu is there, and only where the pass's last scissor lets it be
        CHECK(!ok || !is(at(px, 39, 12), kWhite));
        return ok;
    }
    bool frame(const How& how) { return frame(scene(), how); }
    bool frame() { return frame(scene(), How{}); }
    // How many frames it takes until done() says so. -1: a frame was not shown, or it never did.
    template<class F> int frames_until(F done) {
        for (int n = 0; n < 80; ++n) {
            if (!frame()) return -1;
            if (done()) return n;
        }
        return -1;
    }
    bool ours() const { return is(at(px, 48, 40), kSkyRaw); }
    bool theirs() const { return is(at(px, 48, 40), kRed) && is(at(px, 10, 40), kRed); }
    bool black() const { return px[0] + px[1] + px[2] == 0 && is(at(px, 10, 40), {0, 0, 0}); }
};
}  // namespace

NXTEST(menu_white_after_our_scene) {
    Only r;
    REQUIRE(r.begin());
    struct Restore {
        extras::HdrState before = extras::hdr_state();
        ~Restore() { extras::hdr_set_state(before); }
    } restore;
    extras::HdrState h;
    h.scene_hdr = true;
    h.output = extras::OutputKind::ScRgb;
    h.paper_white_nits = 80;                 // scRGB 1.0, so the sky fits on the test's SDR target
    h.ui_nits = 100;
    extras::hdr_set_state(h);
    REQUIRE(r.frame());                        // the settings for the next frame
    REQUIRE(r.frame());
    CHECK_EQ(extras::hdr_output_white_nits(h), h.ui_nits);
    Only::How flat;
    flat.keep_scene = true;
    flat.place = flat.finished = false;
    for (auto shown : {own::Shown::No3D, own::Shown::Nothing, own::Shown::NotDrawn, own::Shown::Held, own::Shown::No3D}) {
        own::shown(own::frame_number(), shown);
        REQUIRE(r.frame(flat));
        CHECK_EQ(extras::hdr_output_white_nits(h), shown == own::Shown::No3D ? h.ui_nits : h.paper_white_nits);
    }
    extras::hdr_set_state(restore.before);
    REQUIRE(r.frame(flat));
}

NXTEST(the_scene_is_left_out) {
    Only r;
    REQUIRE(r.begin());
    REQUIRE(r.frame());
    CHECK(r.ours());
    CHECK_EQ(r.did.passes, 0u);              // ours has to have worked once
    CHECK_EQ(r.samples, 0ull);
    for (int i = 0; i < 6; ++i) {
        REQUIRE(r.frame());
        CHECK(r.ours());
        CHECK_EQ(r.did.passes, 1u);
        CHECK_EQ(r.did.clears, 1u);
        CHECK_EQ(r.samples, 1ull);           // not counted: seen
    }
    Only::How how;
    how.calls = true;                        // the lists a pass calls are part of it
    REQUIRE(r.frame(how));
    CHECK_EQ(r.did.passes, 1u);
    CHECK_EQ(r.did.clears, 2u);
    how = {};
    how.draws = 40;
    REQUIRE(r.frame(how));
    CHECK_EQ(r.did.draws, 40u);
}

namespace {
std::atomic<bool> g_hold{false}, g_poor{false};   // our pipelines take their time, and there is no memory for them
std::atomic<const char*> g_refused{nullptr};      // and the driver refuses this one
struct Slow {
    Slow() {
        own::pipeline_result_for_test = [](const char* name) {
            while (g_hold && !own::pipelines_stopped()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            if (const char* refused = g_refused; refused && !std::strcmp(refused, name)) return VK_ERROR_UNKNOWN;
            return g_poor ? VK_ERROR_OUT_OF_DEVICE_MEMORY : VK_SUCCESS;
        };
    }
    ~Slow() {
        own::pipeline_result_for_test = nullptr;
        g_hold = g_poor = false;
        g_refused = nullptr;
    }
};
}  // namespace

// While our renderer starts the game's picture is shown and its scene is drawn. Ours goes in when it is ready, and only then the scene can be left out.
NXTEST(a_slow_start) {
    const Slow slow;
    Only r;
    r.slow = g_hold = true;
    REQUIRE(r.begin());
    for (int i = 0; i < 6; ++i) {
        const uint32_t n = own::frame_number();
        REQUIRE(r.frame());
        CHECK(r.theirs());
        CHECK_EQ(r.did.passes, 0u);
        CHECK_MSG(own::shown_in(n) == own::Shown::Starting, own::shown_name(own::shown_in(n)));
    }
    g_hold = false;
    const auto t0 = std::chrono::steady_clock::now();
    for (bool ready = false; !ready;) {
        REQUIRE(r.frame());
        CHECK_EQ(r.did.passes, 0u);
        ready = r.ours();
        CHECK(ready || r.theirs());
        REQUIRE(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(60));
    }
    // Ours may have lacked a pipeline in its first scene. The game's is drawn for a while after that.
    REQUIRE(r.frames_until([&] { return r.did.passes == 1u; }) >= 0);
    for (int i = 0; i < 4; ++i) {
        REQUIRE(r.frame());
        CHECK(r.ours());
        CHECK_EQ(r.did.passes, 1u);
    }
}

// A scene needs a pipeline that is not there: nothing waits for it, and the game's picture is shown until it is. In a battle with hidden ground too, which
// is not left to the game for that.
NXTEST(a_pipeline_that_comes_later) {
    const Slow slow;
    Only r;
    r.slow = true;
    REQUIRE(r.begin());
    int waited = 0;                          // frames until ours was back
    const auto wait_for_ours = [&](const std::shared_ptr<const own::FrameScene>& f, const Only::How& how) {
        const auto t0 = std::chrono::steady_clock::now();
        waited = 0;
        do {
            ++waited;
            if (!r.frame(f, how) || std::chrono::steady_clock::now() - t0 > std::chrono::seconds(60)) return false;
        } while (!r.ours() && r.theirs());
        return !r.theirs();
    };
    REQUIRE(wait_for_ours(r.scene(), {}));
    auto tex = r.app.make_texture_2d(NVN_FORMAT_RGBA8, 16, 16);
    REQUIRE(tex != nullptr);
    std::memset(tex->pool->base() + tex->offset, 255, tex->size);
    nvn::be::GuestHeader header;
    std::memcpy(&header, tex->obj.get(), sizeof header);
    // A scene that goes on from the last one may have our last picture for a moment. Never one after a cut, or from somewhere else.
    enum class Kind { GoesOn, Cut, Elsewhere, Covered };
    for (const Kind kind : {Kind::GoesOn, Kind::Cut, Kind::Elsewhere, Kind::Covered}) {
        const bool covered = kind == Kind::Covered;
        auto f = std::make_shared<own::FrameScene>(*r.scene());
        auto s = std::make_shared<own::Scene>(*f->world);
        f->world = s;
        for (own::Draw& d : s->draws) {
            d.geometry.strip = true;
            // Each has a pipeline that nobody had: as it is, VK_FORMAT_R32G32B32A32_SFLOAT, R16G16B16A16_SNORM, R16G16B16A16_SFLOAT
            if (kind != Kind::GoesOn) d.geometry.normal.format = kind == Kind::Cut ? 109 : covered ? 97 : 92;
        }
        s->cut = kind == Kind::Cut;
        if (kind == Kind::Elsewhere) {
            s->has_previous = true;
            for (float& v : s->previous_view_projection) v = 7;
        }
        Only::How how;
        auto view = std::make_shared<own::Sight>();
        if (covered) {
            const float projection[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0.1f, 0, 0, -1, 1};
            std::copy_n(projection, 16, s->view_projection);
            s->instances.front().world[11] = 0;
            s->sight = view;
            view->battle = std::make_shared<own::SightBattle>();
            view->owner = 1;
            view->pattern = uint64_t{own::texture_tag(reinterpret_cast<uint64_t>(header.host))} << 32 | static_cast<uint32_t>(tex->id);
            view->cell = view->scale = view->weight = view->opacity = view->colour[1] = 1;
            view->low = 1;
            view->high = 2;
            view->covered.fill(255);
            how.keep_scene = true;
        } else {
            REQUIRE(r.frames_until([&] { return r.did.passes == 1u; }) >= 0);   // the game's scene is left out by now
        }
        g_hold = true;
        const uint64_t t0 = nvn::be::gpu::own_missed().times;
        for (int i = 0; i < 6; ++i) {
            const uint32_t n = own::frame_number();
            REQUIRE(r.frame(f, how));            // it would hang if anybody waited
            if (!i && kind == Kind::GoesOn) {    // our last picture went in for the scene that had been left out
                CHECK(r.ours());
                CHECK_MSG(own::shown_in(n) == own::Shown::Again || own::shown_in(n) == own::Shown::Older, own::shown_name(own::shown_in(n)));
                continue;
            }
            CHECK(r.theirs());
            CHECK_EQ(r.did.passes, 0u);
            CHECK_MSG(own::shown_in(n) == own::Shown::Starting, own::shown_name(own::shown_in(n)));
        }
        CHECK_EQ(nvn::be::gpu::own_missed().times, t0);
        CHECK(!view->battle || (!view->battle->refused.load() && !view->battle->shown.load()));
        g_hold = false;
        REQUIRE(wait_for_ours(f, how));
        CHECK_MSG(waited >= 30, "ours went and came back too soon");
        if (covered) {
            CHECK(!view->battle->refused.load() && view->battle->shown.load());
            const uint8_t* p = at(r.px, 10, 40);
            CHECK(p[0] <= 2 && p[1] > 100 && p[2] <= 2);
            REQUIRE(wait_for_ours(r.scene(), {}));
        }
    }
}

// The game ends while our renderer starts: that is broken off, and the next one starts as ever.
NXTEST(a_start_that_is_broken_off) {
    const Slow slow;
    for (const bool frames : {false, true}) {
        Only r;
        r.slow = g_hold = true;
        REQUIRE(r.begin());
        if (frames) {
            REQUIRE(r.frame());
            CHECK(r.theirs());
        }
        CHECK_EQ(r.app.validation().errors, 0ull);
        const auto t0 = std::chrono::steady_clock::now();
        r.app.shutdown();
        CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(20));
        CHECK(!own::part_unavailable("surfaces") && !own::part_unavailable("crowd"));
    }
    g_hold = false;
    Only r;
    REQUIRE(r.begin());
    REQUIRE(r.frame());
    CHECK(r.ours());
}

namespace {
std::string_view g_none;                      // the picture or buffer that there is no memory for
int g_none_asked = 0;
struct Shortage {
    Shortage() {
        g_none = "-";
        g_none_asked = 0;
        gfx::allocation_result_for_test = [](const char* name) {
            if (g_none != name) return VK_SUCCESS;
            ++g_none_asked;
            return VK_ERROR_OUT_OF_DEVICE_MEMORY;
        };
    }
    ~Shortage() { gfx::allocation_result_for_test = nullptr; }
};
}  // namespace

// Without memory for the pipelines or for a buffer the game's picture stays for a while, and then it is tried again, the next time after twice as long.
// The buffer is known by its name, also one that is not the renderer's own.
NXTEST(a_start_without_memory) {
    const Slow slow;
    const Shortage shortage;
    struct Threads {
        ~Threads() { own::no_threads_for_test = own::NoThreads::None; }
    } const threads;
    for (const int tries : {1, 2}) {
        for (const char* buffer : {"", "own frame", "own exposure not measured", "a thread"}) {   // the last: not even a thread for the start
            Only r;
            g_poor = !*buffer;
            g_none = *buffer ? buffer : "-";
            own::no_threads_for_test = std::strcmp(buffer, "a thread") ? own::NoThreads::None : own::NoThreads::All;
            REQUIRE(r.begin());
            const int until = tries == 1 ? 300 : 900;
            for (int i = 0; i < until - 50; ++i) {
                REQUIRE(r.frame());
                CHECK(r.theirs());
                CHECK_EQ(r.did.passes, 0u);
            }
            for (const auto t0 = std::chrono::steady_clock::now(); !own::start_problem() && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(20);) std::this_thread::yield();
            if (std::string_view(buffer).starts_with("own")) CHECK_EQ(std::string(own::last_not_made().text), std::string(buffer) + " (VkResult -2)");
            g_poor = false;
            own::no_threads_for_test = own::NoThreads::None;
            g_none = "-";
            int n = until - 50;
            for (; n < until + 100 && !r.ours(); ++n) REQUIRE(r.frame());
            CHECK(n > until - 10 && n < until + 10);
            REQUIRE(r.frame());
            CHECK(r.ours());
            CHECK_EQ(r.did.passes, 1u);
        }
    }
}

NXTEST(a_refused_texture_upload_retries_after_300_presents) {
    static PFN_vkQueueSubmit submit;
    static thread_local bool gap;
    static std::atomic<bool> refuse;
    Only r;
    r.from_game = true;
    REQUIRE(r.begin());
    (void)nvn::be::gpu::astc_gpu_enabled(true);
    refuse = true;
    gfx::allocation_result_for_test = [](const char* name) {
        if (!std::strcmp(name, "own no texture")) gap = true;
        return VK_SUCCESS;
    };
    submit = std::exchange(vkQueueSubmit, [](VkQueue q, uint32_t n, const VkSubmitInfo* s, VkFence f) {
        if (std::exchange(gap, false) && refuse.exchange(false)) return VK_ERROR_UNKNOWN;
        return submit(q, n, s, f);
    });
    struct Restore {
        ~Restore() { vkQueueSubmit = submit; gfx::allocation_result_for_test = nullptr; }
    } const restore;
    own::set_view(own::View::Own);
    for (int i = 0; i < 250; ++i) {
        REQUIRE(r.frame());
        CHECK(r.theirs());
    }
    CHECK(!refuse && own::wanted() && !own::refused_for_good());
    CHECK(own::start_problem() && std::strstr(own::start_problem(), "will retry"));
    CHECK(std::strstr(own::last_not_made().text, "vkQueueSubmit"));
    int n = 250;
    for (; n < 400 && !r.ours(); ++n) REQUIRE(r.frame());
    CHECK(n > 290 && n < 310);
    CHECK(r.ours() && !own::start_problem());
}

// There is no thread for the start, and no memory for the line that says so: it is tried again all the same, and nothing of it gets into the frame.
NXTEST(a_start_without_a_thread_or_a_word) {
    const Slow slow;
    static std::atomic<int> lines;
    lines = 0;
    struct Aids {
        Aids() {
            own::no_threads_for_test = own::NoThreads::All;
            log_set_sink([](LogLevel, const char* line, void*) {
                if (std::strstr(line, "no thread") && ++lines) throw std::bad_alloc();
            }, nullptr);
        }
        ~Aids() { own::no_threads_for_test = own::NoThreads::None; log_set_sink(nullptr, nullptr); }
    } const aids;
    Only r;
    REQUIRE(r.begin());
    for (int i = 0; i < 250; ++i) {
        REQUIRE(r.frame());
        CHECK(r.theirs());
    }
    CHECK_EQ(lines.load(), 1);
    CHECK(own::start_problem() && std::strstr(own::start_problem(), "will retry"));
    own::no_threads_for_test = own::NoThreads::None;
    int n = 250;
    for (; n < 400 && !r.ours(); ++n) REQUIRE(r.frame());
    CHECK(n > 290 && n < 310);
}

// The start itself runs and gets no threads for the pipelines. It leaves nothing open, not even their file, and is tried again.
NXTEST(a_start_without_makers) {
    const Slow slow;
    struct Threads {
        Threads() { own::no_threads_for_test = own::NoThreads::Orders; }
        ~Threads() { own::no_threads_for_test = own::NoThreads::None; }
    } const threads;
    Only r;
    r.slow = true;
    REQUIRE(r.begin());
    const auto within = [&](auto done) {
        for (const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(60); !done();)
            if (std::chrono::steady_clock::now() > end || !r.frame()) return false;
        return true;
    };
    REQUIRE(within([] { return own::pipelines_short() && !own::pipelines_open(); }));
    for (int i = 0; i < 20; ++i) {
        REQUIRE(r.frame());
        CHECK(r.theirs() && r.did.passes == 0 && !own::pipelines_open() && !own::orders_on());
    }
    own::no_threads_for_test = own::NoThreads::None;
    REQUIRE(within([&] { return r.ours(); }));
    CHECK(own::pipelines_open() && own::orders_on());
}

// Only the pipeline that puts ours into the game's picture, or the one of the marks, has no memory: the game's stays, and ours comes back.
NXTEST(a_shortage_for_one_pipeline) {
    for (const char* name : {"our picture under the menus", "marks of the game"}) {
        static const char* lacks;
        lacks = name;
        struct Lacks {
            Lacks() { own::pipeline_result_for_test = [](const char* n) { return lacks && !std::strcmp(n, lacks) ? VK_ERROR_OUT_OF_DEVICE_MEMORY : VK_SUCCESS; }; }
            ~Lacks() { own::pipeline_result_for_test = nullptr; }
        } const lacking;
        Only r;
        REQUIRE(r.begin());
        for (int i = 0; i < 100; ++i) {
            REQUIRE(r.frame());
            if (i >= 2) CHECK(r.theirs() && r.did.passes == 0);
        }
        lacks = nullptr;
        int n = 100;
        for (; n < 700 && !r.ours(); ++n) REQUIRE(r.frame());
        std::printf("    %s: ours after %d frames\n", name, n);
        CHECK(n > 290 && n < 620);
        for (int i = 0; i < 5; ++i) {
            REQUIRE(r.frame());
            CHECK(r.ours());
        }
    }
}

// The memory runs out for a picture that ours cannot do without: the game's stays, its scene is drawn, nobody asks in each frame, and ours comes back.
NXTEST(a_shortage_of_memory) {
    const Shortage shortage;
    for (const bool only : {false, true}) {
        for (const char* name : {"own scene colour", "own scene depth", "own picture"}) {
            Only r;
            REQUIRE(r.begin(NVN_FORMAT_RGBA8, only));
            g_none = name;
            g_none_asked = 0;
            for (int i = 0; i < 100; ++i) {
                REQUIRE(r.frame());
                if (i < 2) continue;             // before ours has failed the game's scene can be left out
                CHECK(r.theirs());
                CHECK_EQ(r.did.passes, 0u);
            }
            CHECK_EQ(g_none_asked, 1);
            g_none = "-";
            int n = 100;
            for (; n < 500 && !r.ours(); ++n) REQUIRE(r.frame());
            CHECK_MSG(n > 290 && n < 310, name);
            CHECK(r.frames_until([&] { return r.did.passes == (only ? 1u : 0u); }) >= 0);
            for (int i = 0; i < 10; ++i) {
                REQUIRE(r.frame());
                CHECK(r.ours());
            }
        }
    }
}

// [diag] refuse_own_picture with refuse_own_picture_after: the memory is gone while ours is on screen. The game's picture takes over at once and ours comes back.
NXTEST(a_shortage_while_ours_is_shown) {
    struct Aid {
        explicit Aid(double after) { set("own scene colour", std::to_string(after).c_str(), "0.5"); }
        ~Aid() { set("", "0", "20"); }
        static void set(const char* name, const char* after, const char* seconds) {
            config_set("diag", "refuse_own_picture", name);
            config_set("diag", "refuse_own_picture_after", after);
            config_set("diag", "refuse_own_picture_seconds", seconds);
        }
    };
    using Clock = std::chrono::steady_clock;
    for (const bool only : {false, true}) {
        // The time until the refusal counts from the first request, and ours is shown only once its pipelines are made.
        // How long that takes on this card is measured first, without the aid.
        double start = 0;
        {
            Only first;
            const auto began = Clock::now();
            REQUIRE(first.begin(NVN_FORMAT_RGBA8, only));
            do {
                REQUIRE(first.frame());
                start = std::chrono::duration<double>(Clock::now() - began).count();
            } while (!first.ours() && start < 120);
            REQUIRE(first.ours());
        }
        const Aid aid(2 + 2 * start);
        Only r;
        REQUIRE(r.begin(NVN_FORMAT_RGBA8, only));
        const auto end = Clock::now() + std::chrono::seconds(60 + static_cast<int>(4 * start));
        const auto frames_while = [&](auto going) {
            int n = 0;
            for (; going(); ++n)
                if (Clock::now() > end || !r.frame()) return -1;
            return n;
        };
        REQUIRE(r.frame());
        REQUIRE(frames_while([&] { return !r.ours(); }) >= 0);
        const int before = frames_while([&] { return r.ours(); });
        const int between = frames_while([&] { return !r.theirs(); });
        const int theirs = frames_while([&] { return r.theirs(); });
        std::printf("    only %d: ours after %.1f s, then in %d frames, neither in %d, the game's in %d\n", only, start, before,
                    between, theirs);
        CHECK(before > 5);
        CHECK(between >= 0 && between <= 2);     // the scene of the game was left out of what is already recorded
        CHECK(theirs >= static_cast<int>(own::kPipelineRetry) - 10);
        for (int i = 0; i < 20; ++i) {
            CHECK(r.ours());
            REQUIRE(r.frame());
        }
    }
}

// The driver refuses a pipeline of ours, one of the start or one that the scene needs: the game's picture stays, and its scene is drawn.
NXTEST(a_pipeline_that_is_refused) {
    const struct OneStep {                       // then the solid things need "the world"
        OneStep() { config_set("gfx", "own_world_depth_first", "false"); }
        ~OneStep() { config_set("gfx", "own_world_depth_first", "true"); }
    } one;
    const Slow slow;
    for (const bool only : {false, true}) {
        for (const char* name : {"crowd", "the world"}) {
            g_refused = name;
            Only r;
            r.slow = only;                       // with threads that make them, or without
            REQUIRE(r.begin(NVN_FORMAT_RGBA8, only));
            const auto game = [&] {
                const uint32_t n = own::frame_number();
                CHECK(r.frame());
                CHECK(r.theirs());
                CHECK_EQ(r.did.passes, 0u);
                return own::shown_in(n);
            };
            own::Shown how = own::Shown::Starting;           // until the driver has answered
            const auto t0 = std::chrono::steady_clock::now();
            while (how == own::Shown::Starting && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(20)) how = game();
            const bool starts = std::string_view(name) != "crowd";        // without that one ours does not start at all, and from then on the game's is the view
            for (int i = 0; i < 90; ++i, how = game()) CHECK(starts ? how == own::Shown::NotDrawn : !own::wanted());
            if (!starts) CHECK(own::start_problem() && std::strstr(own::start_problem(), "refused a {renderer} shader") && own::refused_for_good());
        }
    }
}

// Why a scene is not ours: a shader that was refused, too little memory and a picture that cannot be put up have different words, for the player once and in
// the log with what it was and the driver's answer. What others of the world's pipelines failed for, which the scene can do without, does not change them.
NXTEST(why_a_scene_is_not_ours) {
    struct OneStep {
        OneStep() { config_set("gfx", "own_world_depth_first", "false"); }
        ~OneStep() { config_set("gfx", "own_world_depth_first", "true"); }
    } const one;
    static const char* what;
    static VkResult answer, others;
    static std::atomic<int> others_asked;
    struct Denies {
        std::vector<std::string> lines;
        Denies() {
            gfx::allocation_result_for_test = [](const char* name) { return std::strcmp(name, what) ? VK_SUCCESS : answer; };
            own::pipeline_result_for_test = [](const char* name) {
                if (!std::strcmp(name, what)) return answer;
                if (others == VK_SUCCESS || std::strncmp(name, "the world, ", 11)) return VK_SUCCESS;
                ++others_asked;
                return others;
            };
            log_set_sink([](LogLevel, const char* line, void* me) { static_cast<Denies*>(me)->lines.push_back(line); }, this);
        }
        ~Denies() { log_set_sink(nullptr, nullptr); own::pipeline_result_for_test = gfx::allocation_result_for_test = nullptr; }
    };
    const struct { const char* what; VkResult answer; const char* notice; const char* log; VkResult others = VK_SUCCESS; bool threads = false; } kCases[] = {
        {"the world", VK_ERROR_UNKNOWN, "refused a shader pipeline", "the driver refused a pipeline that it needs. The last thing that was not made: the pipeline for the world (VkResult -13)"},
        {"the world", VK_ERROR_OUT_OF_DEVICE_MEMORY, "ran out of memory for this scene", "there is no memory for something in it. The last thing that was not made: the pipeline for the world (VkResult -2)"},
        {"own scene colour", VK_ERROR_OUT_OF_DEVICE_MEMORY, "ran out of memory for this scene", "there is no memory for something in it. The last thing that was not made: own scene colour (VkResult -2)"},
        {"our picture under the menus", VK_ERROR_OUT_OF_DEVICE_MEMORY, "ran out of memory for this scene", "The last thing that was not made: the pipeline for our picture under the menus (VkResult -2)"},
        {"our picture under the menus", VK_ERROR_UNKNOWN, "could not put its picture", "could not be put into the game's image. The last thing that was not made: the pipeline for our picture under the menus (VkResult -13)"},
        {"the world", VK_ERROR_OUT_OF_DEVICE_MEMORY, "ran out of memory for this scene", "there is no memory for something in it", VK_ERROR_UNKNOWN},
        {"the world", VK_ERROR_UNKNOWN, "refused a shader pipeline", "the driver refused a pipeline that it needs", VK_ERROR_OUT_OF_DEVICE_MEMORY},
        // The same when threads make them.
        {"the world", VK_ERROR_OUT_OF_DEVICE_MEMORY, "ran out of memory for this scene", "there is no memory for something in it", VK_ERROR_UNKNOWN, true},
        {"the world", VK_ERROR_UNKNOWN, "refused a shader pipeline", "the driver refused a pipeline that it needs", VK_ERROR_OUT_OF_DEVICE_MEMORY, true},
        {"our picture under the menus", VK_ERROR_OUT_OF_DEVICE_MEMORY, "ran out of memory for this scene", "there is no memory for something in it", VK_SUCCESS, true},
    };
    for (const auto& c : kCases) {
        what = c.what;
        answer = c.answer;
        others = c.others;
        others_asked = 0;
        Only r;
        r.slow = c.threads;
        modnotice::reset_for_tests();
        Denies denies;
        REQUIRE(r.begin(NVN_FORMAT_RGBA8, false));
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        const auto waits = [&] { return c.threads && modnotice::entries_for_tests().empty() && std::chrono::steady_clock::now() < end; };
        for (int i = 0; i < 40 || waits(); ++i) {
            REQUIRE(r.frame());
            CHECK(r.theirs());
        }
        const auto notices = modnotice::entries_for_tests();
        CHECK_EQ(notices.size(), size_t{1});
        CHECK_MSG(!notices.empty() && notices[0].text.find(c.notice) != std::string::npos && notices[0].duplicates == 1, notices.empty() ? "none" : notices[0].text.c_str());
        const auto told = std::count_if(denies.lines.begin(), denies.lines.end(), [&](const std::string& l) { return l.find("a scene cannot be ours: ") != std::string::npos && l.find(c.log) != std::string::npos; });
        CHECK_EQ(told, 1);
        CHECK_EQ(others_asked > 0, others != VK_SUCCESS);
        modnotice::reset_for_tests();
    }
}

// The game ends while a scene still needs a new pipeline. Stopping the compiler must not blame the card.
NXTEST(no_driver_notice_while_leaving) {
    config_set("gfx", "own_world_depth_first", "false");
    Only r;
    modnotice::reset_for_tests();
    struct Restore {
        ~Restore() {
            config_set("gfx", "own_world_depth_first", "true");
            own::pipeline_result_for_test = nullptr;
            own::stop_pipelines(false);
            modnotice::reset_for_tests();
        }
    } const restore;
    own::pipeline_result_for_test = [](const char* name) {
        if (std::strcmp(name, "the world")) return VK_SUCCESS;
        own::stop_pipelines(true);
        return VK_ERROR_UNKNOWN;
    };
    REQUIRE(r.begin(NVN_FORMAT_RGBA8, false));
    REQUIRE(r.frame());
    CHECK(own::pipelines_stopped() && r.theirs());
    CHECK(modnotice::entries_for_tests().empty());
}

// A mark that there is no memory for is not there at all: the graph does not promise it, and the recording goes on as before.
NXTEST(a_mark_without_memory) {
    Only r;
    REQUIRE(r.begin());
    auto& api = r.app.api;
    NVNcommandBuffer* c = r.cb->obj.get();
    api.nvnCommandBufferBeginRecording(c);
    nvn::be::CmdList& list = *nvn::be::graph_recording::current<nvn::be::CommandBuffer>(r.command())->rec;
    for (const own::Mark mark : {own::Mark::SceneBegin, own::Mark::NotCalled, own::Mark::Finished, own::Mark::Place}) {
        const auto graph = own::new_graph_frame();
        int failed = 0;
        for (int at = 0; at < 20; ++at) {
            list.bytes.shrink_to_fit();
            list.held.shrink_to_fit();
            const size_t bytes = list.bytes.size();
            const uint32_t records = list.record_count;
            const auto* const meter = list.meter;
            bool thrown = false;
            test::t_until_no_memory = at;
            try {
                (void)own::put_mark(r.command(), mark, graph);
            } catch (const std::bad_alloc&) {
                thrown = true;
            }
            test::t_until_no_memory = -1;
            CHECK(list.meter == meter);
            CHECK_EQ(list.record_count, records + !thrown);
            CHECK_EQ(list.bytes.size() == bytes, thrown);
            CHECK_EQ(graph.use_count(), 1 + !thrown);          // the mark has it, and is gone
            CHECK_EQ(graph->finished.load() != nullptr, mark == own::Mark::Finished && !thrown);
            CHECK_EQ(graph->place.load() != nullptr, mark == own::Mark::Place && !thrown);
            CHECK_EQ(graph->uncalled.load(), mark == own::Mark::NotCalled && !thrown);
            if (!thrown) break;
            ++failed;
        }
        CHECK_MSG(failed >= 2 && failed < 20, std::to_string(failed).c_str());   // the mark, and the room for it in one list or the other
    }
    (void)api.nvnCommandBufferEndRecording(c);
}

// Something whose pipeline was refused comes into view and goes again: the picture does not go to and fro with it.
NXTEST(a_refused_thing_comes_and_goes) {
    struct OneStep {
        OneStep() { config_set("gfx", "own_world_depth_first", "false"); }
        ~OneStep() { config_set("gfx", "own_world_depth_first", "true"); }
    } const one;
    const Slow slow;
    g_refused = "the world, holes";
    Only r;
    REQUIRE(r.begin(NVN_FORMAT_RGBA8, false));
    const auto without = r.scene();
    auto with = std::make_shared<own::FrameScene>(*without);
    {
        auto s = std::make_shared<own::Scene>(*without->world);
        s->materials.emplace_back();
        s->instances[0].material_index = 0;
        s->draws[0].dots = own::dots(0.5f, true);
        with->world = std::move(s);
    }
    REQUIRE(r.frames_until([&] { return r.ours(); }) >= 0);
    modnotice::reset_for_tests();
    int changes = 0, whole = 0;
    bool ours = true;
    for (int i = 0; i < 200; ++i) {
        const bool refused = i % 10 < 5;
        REQUIRE(r.frame(refused ? with : without, {}));
        if (refused) CHECK(r.theirs());
        changes += r.ours() != ours;
        ours = r.ours();
    }
    CHECK_MSG(changes <= 4, std::to_string(changes).c_str());
    for (; whole < 200 && !r.ours(); ++whole) REQUIRE(r.frame(without, {}));
    CHECK_MSG(whole >= 20 && whole < 130, std::to_string(whole).c_str());
    for (int i = 0; i < 5; ++i) {
        REQUIRE(r.frame(without, {}));
        CHECK(r.ours());
    }
    // In view for one scene or two, and out of it for one to five.
    changes = 0;
    ours = true;
    const auto show = [&](const std::shared_ptr<const own::FrameScene>& s) {
        if (!r.frame(s, {})) return false;
        changes += r.ours() != ours;
        ours = r.ours();
        return true;
    };
    for (int i = 0; i < 50; ++i) {
        for (int k = 0; k <= i / 25; ++k) {
            REQUIRE(show(with));
            CHECK(r.theirs());
        }
        for (int k = 0; k <= i % 5; ++k) REQUIRE(show(without));
    }
    CHECK_MSG(changes <= 4, std::to_string(changes).c_str());
    for (whole = 0; whole < 200 && !r.ours(); ++whole) REQUIRE(r.frame(without, {}));
    CHECK_MSG(whole < 130, std::to_string(whole).c_str());
    CHECK(modnotice::stats_for_tests().posted == 1);
    CHECK(modnotice::stats_for_tests().coalesced == 0);
    modnotice::reset_for_tests();
}

NXTEST(what_is_not_known_is_drawn) {
    Only r;
    REQUIRE(r.begin());
    REQUIRE(r.frame());
    Only::How how;
    how.end = false;                         // the pass goes on in another recording, or its end was lost
    REQUIRE(r.frame(how));
    CHECK_EQ(r.did.passes, 0u);
    CHECK_EQ(r.did.drawn_passes, 1u);
    CHECK_EQ(r.samples, 0ull);
    how = {};
    how.foreign = true;
    REQUIRE(r.frame(how));
    CHECK_EQ(r.did.passes, 0u);
    CHECK_EQ(r.did.drawn_passes, 1u);
    how = {};
    how.read = false;                        // nobody read a scene for this graph
    REQUIRE(r.frame(how));
    CHECK_EQ(r.did.passes + r.did.drawn_passes, 0u);
    REQUIRE(r.frame());
    CHECK_EQ(r.did.passes, 1u);
}

// Another view, a scene of ours that is lost: a full picture in every frame, and the game's own scene back in the next.
NXTEST(back_to_the_games_scene) {
    Only r;
    REQUIRE(r.begin());
    REQUIRE(r.frame());
    REQUIRE(r.frame());
    CHECK_EQ(r.did.passes, 1u);
    for (const auto view : {own::View::Game, own::View::Split}) {
        own::set_view(view);
        REQUIRE(r.frame());
        CHECK_EQ(r.did.passes, 0u);
        CHECK(is(at(r.px, 48, 40), kRed));
        own::set_view(own::View::Own);
        REQUIRE(r.frame());
        CHECK(r.ours());
        REQUIRE(r.frame());
        CHECK_EQ(r.did.passes, 1u);
    }
    const auto drawn_for_a_while = [&] {
        for (int i = 0; i < 3; ++i) {
            REQUIRE(r.frame());
            CHECK(r.ours());
            CHECK_EQ(r.did.passes, 0u);
        }
        const int n = r.frames_until([&] { return r.did.passes != 0; });
        std::printf("    the scene is left out again after %d frames\n", n + 3);
        CHECK(n >= 0);
        CHECK(r.ours());
    };
    // Known before anything is left out: the game's picture in that very frame, and ours again in the next.
    Only::How refused;
    refused.refused = true;
    const auto theirs_once = [&](std::shared_ptr<const own::FrameScene> scene, const Only::How& how) {
        REQUIRE(r.frame(std::move(scene), how));
        CHECK_EQ(r.did.passes, 0u);
        CHECK(r.theirs());
        REQUIRE(r.frame());
        CHECK_EQ(r.did.passes, 0u);          // the game's picture was up: ours has to go in once first
        CHECK(r.ours());
        REQUIRE(r.frame());
        CHECK_EQ(r.did.passes, 1u);
        CHECK(r.ours());
    };
    theirs_once(nullptr, {});                // ours was not read after all
    theirs_once(r.scene(kW, kW), {});        // another shape
    theirs_once(r.scene(), refused);
    // Not known: our mark is in a recording that never comes.
    Only::How how;
    how.lost = true;
    REQUIRE(r.frame(how));
    CHECK_EQ(r.did.passes, 1u);
    drawn_for_a_while();
}

// What ours showed says nothing about a scene that does not go on from it. The game's is drawn once more, so if ours fails there, its picture is there and
// not an old one of ours.
NXTEST(after_a_gap_both_are_drawn) {
    Only r;
    REQUIRE(r.begin());
    const auto with = [&](auto change) {
        auto f = std::make_shared<own::FrameScene>(*r.scene());
        auto w = std::make_shared<own::Scene>(*f->world);
        change(*w);
        f->world = std::move(w);
        return std::shared_ptr<const own::FrameScene>(std::move(f));
    };
    const auto goes_on = [](own::Scene& w) {
        std::copy_n(w.view_projection, 16, w.previous_view_projection);
        w.has_previous = true;
    };
    const auto steady = [&] {
        CHECK(r.frames_until([&] { return r.did.passes != 0; }) >= 0 && r.ours());
    };
    const auto film = [&](int frames) {
        Only::How how;
        how.read = how.finished = how.place = false;
        for (int i = 0; i < frames; ++i) REQUIRE(r.frame(nullptr, how));
    };
    struct Case { const char* name; std::function<void()> before; std::function<void(own::Scene&)> scene; bool gap; };
    const Case cases[] = {
        {"the next frame", [] {}, [](own::Scene&) {}, false},
        {"the same camera", [] {}, goes_on, false},
        {"one present without a graph", [&] { film(1); }, [](own::Scene&) {}, false},
        {"a graph with the game's picture", [] { own::interrupted(); }, [](own::Scene&) {}, true},
        {"a film", [&] { film(3); }, [](own::Scene&) {}, true},
        {"a cut", [] {}, [](own::Scene& w) { w.cut = true; }, true},
        {"another camera", [] {}, [&](own::Scene& w) { goes_on(w); w.previous_view_projection[3] += 0.25f; }, true},
    };
    for (const Case& k : cases) {
        for (const bool fails : {false, true}) {
            steady();
            k.before();
            const uint32_t n = own::frame_number();
            REQUIRE(r.frame(with([&](own::Scene& w) {
                k.scene(w);
                if (fails) w.clear_draws = std::exchange(w.draws, {});   // nothing of it can be drawn
            }), {}));
            const bool ok = r.did.passes == (k.gap ? 0u : 1u) && (fails && k.gap ? r.theirs() : r.ours()) &&
                            own::shown_in(n) == (!fails ? own::Shown::Ours : k.gap ? own::Shown::NotDrawn : own::Shown::Again);
            if (!ok) std::printf("    %s%s: %u passes left out, shown: %s\n", k.name, fails ? ", ours fails" : "", r.did.passes, own::shown_name(own::shown_in(n)));
            CHECK(ok);
            REQUIRE(r.frame());
            if (!fails) CHECK_EQ(r.did.passes, 1u);
        }
    }
}

// The end of a graph comes when its frame has been presented: it does not draw its scene into the next one, nor take that one's turn.
NXTEST(an_end_that_comes_late) {
    Only r;
    REQUIRE(r.begin());
    auto& api = r.app.api;
    auto other = r.app.make_texture_2d(NVN_FORMAT_RGBA8, kW, kH, NVN_TEXTURE_FLAGS_COMPRESSIBLE);
    REQUIRE(other != nullptr);
    std::unique_ptr<App::CmdBuf> parts[2] = {r.app.make_cmdbuf(), r.app.make_cmdbuf()};
    REQUIRE(parts[0] && parts[1]);
    const float red[4] = {1, 0, 0, 1};
    auto moved = std::make_shared<own::FrameScene>(*r.scene());
    auto world = std::make_shared<own::Scene>(*moved->world);
    world->instances[0].world[3] = 0;        // its square is on the other side
    moved->world = world;
    const auto submit = [&](NVNcommandHandle h) {
        api.nvnQueueSubmitCommands(r.app.queue.get(), 1, &h);
        r.app.finish();
    };
    const auto present = [&](Tex* t) {
        const int idx = r.app.acquire();
        NVNcommandBuffer* c = r.cb->obj.get();
        api.nvnCommandBufferBeginRecording(c);
        const NVNcopyRegion all = {0, 0, 0, kW, kH, 1};
        if (t) api.nvnCommandBufferCopyTextureToTexture(c, t->obj.get(), nullptr, &all, r.app.window_textures[idx]->obj.get(), nullptr, &all, 0);
        r.app.end_and_submit(*r.cb);
        r.app.finish();
        return r.app.present_and_capture(idx, &r.px);
    };
    enum class Its { LeftOut, NotCalled, Cut, CutAndOld, Drawn };   // the late graph's own scene. Cut: not called, and it was lost with a cut. Old: ours is a newer one by then
    for (const Its its : {Its::LeftOut, Its::NotCalled, Its::Cut, Its::CutAndOld, Its::Drawn}) {
        const bool left_out = its != Its::Drawn, cut = its == Its::Cut || its == Its::CutAndOld;
        const std::shared_ptr<const own::FrameScene> placed = cut ? lost_scene(7, true) : moved;
        CHECK(r.frames_until([&] { return r.did.passes != 0; }) >= 0);
        const std::vector<uint8_t> last = r.px;
        CHECK(!is(at(last, 10, 40), kSkyRaw) && is(at(last, 40, 40), kSkyRaw));
        const auto graph = own::new_graph_frame();
        const uint32_t frame = graph->frame;
        if (left_out) own::scene_read(*graph);
        NVNcommandHandle h[2];
        for (int i = 0; i < 2; ++i) {
            NVNcommandBuffer* c = parts[i]->obj.get();
            const uint64_t at = reinterpret_cast<uint64_t>(c);
            api.nvnCommandBufferBeginRecording(c);
            NVNtexture* to[] = {other->obj.get()};
            CHECK(own::put_mark(at, own::Mark::SceneBegin, graph));
            api.nvnCommandBufferSetRenderTargets(c, 1, to, nullptr, nullptr, nullptr);
            api.nvnCommandBufferSetScissor(c, 0, 0, kW, kH);
            api.nvnCommandBufferClearColor(c, 0, red, NVN_CLEAR_COLOR_MASK_RGBA);
            CHECK(own::put_mark(at, own::Mark::SceneEnd, graph));
            if (i && (cut || its == Its::NotCalled)) CHECK(own::put_mark(at, own::Mark::NotCalled, graph));
            if (i) CHECK(own::put_mark(at, own::Mark::Finished, graph) && own::put_mark(at, own::Mark::Place, graph, placed));
            h[i] = api.nvnCommandBufferEndRecording(c);
        }
        own::graph_recorded(*graph);
        own_skipped() = {};
        submit(h[0]);
        CHECK_EQ(own_skipped().passes, left_out ? 1u : 0u);
        REQUIRE(present(nullptr));
        if (its == Its::CutAndOld) REQUIRE(r.frame());
        submit(h[1]);                        // in the time of the next frame
        CHECK(own::shown_in(frame) == own::Shown::Late);
        const uint32_t now = own::frame_number();
        REQUIRE(r.frame());                  // which has its own picture all the same
        CHECK(r.ours() && own::shown_in(now) == own::Shown::Ours);
        CHECK(!is(at(r.px, 10, 40), kSkyRaw) && is(at(r.px, 40, 40), kSkyRaw));
        REQUIRE(present(other.get()));
        if (its == Its::Cut) CHECK(r.ours());    // the picture is from before the cut, and better than black
        else if (left_out) CHECK(is(at(r.px, 48, 4), kSkyRaw) && is(at(r.px, 10, 40), {at(last, 10, 40)[0], at(last, 10, 40)[1], at(last, 10, 40)[2]}));   // our last one
        else CHECK(is(at(r.px, 48, 4), kRed) && is(at(r.px, 10, 40), kRed));                                                                          // the game's
    }
}

// The game's upscaler keeps a history from frame to frame. It misses the frames that it is left out of, so it must not go on from before them.
NXTEST(an_upscaler_that_misses_frames) {
    config_set("dlss", "upscaler", "taau");
    Only r;
    REQUIRE(r.begin());
    auto small = r.app.make_texture_2d(NVN_FORMAT_RGBA16F, 32, 24), large = r.app.make_texture_2d(NVN_FORMAT_RGBA16F, kW, kH);
    REQUIRE(small && large);
    const auto host = [](Tex& t) {
        nvn::be::GuestHeader h;
        std::memcpy(&h, t.obj.get(), sizeof h);
        return nvn::be::Ref<nvn::be::Texture>::share(reinterpret_cast<nvn::be::Texture*>(h.host));
    };
    nvn::be::Ref<nvn::be::DlssNet> net(new nvn::be::DlssNet());
    nvn::be::Ref<nvn::be::DlssEval> eval(new nvn::be::DlssEval());
    eval->net = net;
    eval->color = host(*small);
    eval->output = host(*large);
    eval->p.in_size[0] = 32;
    eval->p.in_size[1] = 24;
    eval->p.pre_exposure = 1;
    eval->out_w = kW;
    eval->out_h = kH;
    Only::How how;
    how.upscale = eval.get();
    for (int round = 0; round < 2; ++round) {
        own::set_view(own::View::Game);
        for (int i = 0; i < 2; ++i) REQUIRE(r.frame(how));
        CHECK(nvn::be::dlss_goes_on(*net));
        own::set_view(own::View::Own);
        REQUIRE(r.frame(how));               // both are drawn once
        CHECK(r.did.others == 0 && nvn::be::dlss_goes_on(*net));
        REQUIRE(r.frame(how));
        CHECK(r.did.others == 1 && !nvn::be::dlss_goes_on(*net));
    }
}

// The first picture for another kind of target goes over the game's scene: what it needs is made then.
NXTEST(another_target_gets_both_once) {
    Only r;
    REQUIRE(r.begin());
    auto other = r.app.make_texture_2d(NVN_FORMAT_RGBA8_SRGB, kW, kH, NVN_TEXTURE_FLAGS_COMPRESSIBLE);
    auto twin = r.app.make_texture_2d(NVN_FORMAT_RGBA8, kW, kH, NVN_TEXTURE_FLAGS_COMPRESSIBLE);
    REQUIRE(other && twin);
    REQUIRE(r.frame());
    for (int i = 0; i < 2; ++i) {
        REQUIRE(r.frame());
        CHECK_EQ(r.did.passes, 1u);
        std::swap(r.target, other);
        REQUIRE(r.frame());
        CHECK_EQ(r.did.passes, 0u);
        CHECK(!is(at(r.px, 48, 40), kRed));
    }
    REQUIRE(r.frame());
    CHECK_EQ(r.did.passes, 1u);
    std::swap(r.target, twin);               // another one of the same kind, as with a swap chain
    REQUIRE(r.frame());                      // its image is new: nothing is known of it yet
    REQUIRE(r.frame());
    CHECK_EQ(r.did.passes, 1u);
    std::swap(r.target, twin);
    REQUIRE(r.frame());
    CHECK_EQ(r.did.passes, 1u);
    CHECK(r.ours());
}

// The target is like the last one, but nothing can be drawn into the part of it that is meant. Seen before anything is left out.
NXTEST(a_target_without_the_layer) {
    Only r;
    REQUIRE(r.begin());
    REQUIRE(r.frame());
    REQUIRE(r.frame());
    CHECK_EQ(r.did.passes, 1u);
    Only::How how;
    how.no_layer = true;
    for (int i = 0; i < 2; ++i) {
        REQUIRE(r.frame(how));
        CHECK_EQ(r.did.passes, 0u);
        CHECK(r.theirs());
    }
    REQUIRE(r.frame());
    CHECK_EQ(r.did.passes, 0u);              // ours goes in once before the scene goes
    CHECK(r.ours());
    REQUIRE(r.frame());
    CHECK_EQ(r.did.passes, 1u);
    CHECK(r.ours());
}

// A graph whose picture cannot go in keeps the game's scene, in that very frame, and the next one is ours again.
NXTEST(an_end_that_is_missing_is_seen_first) {
    Only r;
    REQUIRE(r.begin());
    REQUIRE(r.frame());
    Only::How open;                          // the game would still be recording it: what comes is not known
    open.closed = false;
    REQUIRE(r.frame(open));
    CHECK_EQ(r.did.passes, 0u);
    CHECK(r.ours());                         // it came
    for (int missing = 0; missing < 3; ++missing) {
        Only::How how;
        how.finished = missing == 0;
        how.place = missing == 1;
        REQUIRE(r.frame(how));
        CHECK_EQ(r.did.passes, 0u);
        CHECK(r.theirs());
        REQUIRE(r.frame());
        CHECK_EQ(r.did.passes, missing == 1 ? 0u : 1u);   // no target in the frame before: this one shows that it is there again
        CHECK(r.ours());
        REQUIRE(r.frame());
        CHECK_EQ(r.did.passes, 1u);
        CHECK(r.ours());
    }
}

// The same recording twice in one frame: the first time ours, the second time as the game recorded it, whatever the view is by then.
NXTEST(a_recording_that_runs_again) {
    Only r;
    REQUIRE(r.begin());
    REQUIRE(r.frame());
    for (const auto view : {own::View::Game, own::View::Own}) {
        Only::How how;
        how.again = static_cast<int>(view);
        const uint32_t n = own::frame_number();
        REQUIRE(r.frame(how));
        CHECK(own::shown_in(n) == own::Shown::Covered);
        CHECK_EQ(r.did.passes, 1u);
        CHECK_EQ(r.did_again.passes, 0u);
        CHECK_EQ(r.did_again.again, 3u);
        CHECK(r.theirs());
        CHECK(r.alone && !r.alone_again);    // so nothing is generated with our motion
        own::set_view(own::View::Own);
        REQUIRE(r.frame());
        CHECK(r.ours() && r.alone);
        REQUIRE(r.frame());
        CHECK_EQ(r.did.passes, 1u);
        CHECK(r.alone);
    }
}

// An old recording with marks of its own runs again after our picture is in: only on the same target does it go over ours.
NXTEST(an_old_recording_that_runs_again) {
    Only r;
    REQUIRE(r.begin());
    auto aside = r.app.make_texture_2d(NVN_FORMAT_RGBA8, kW, kH, NVN_TEXTURE_FLAGS_COMPRESSIBLE);
    REQUIRE(aside);
    std::unique_ptr<App::CmdBuf> old[2] = {r.app.make_cmdbuf(), r.app.make_cmdbuf()};
    NVNcommandHandle handles[2] = {};
    auto& api = r.app.api;
    for (int i = 0; i < 2; ++i) {
        NVNcommandBuffer* c = old[i]->obj.get();
        api.nvnCommandBufferBeginRecording(c);
        NVNtexture* t[] = {i ? r.target->obj.get() : aside->obj.get()};
        const float red[4] = {1, 0, 0, 1};
        const uint64_t cb = reinterpret_cast<uint64_t>(c);
        const auto graph = own::new_graph_frame();
        api.nvnCommandBufferSetRenderTargets(c, 1, t, nullptr, nullptr, nullptr);
        api.nvnCommandBufferSetViewport(c, 0, 0, kW, kH);
        api.nvnCommandBufferSetScissor(c, 0, 0, kW, kH);
        api.nvnCommandBufferClearColor(c, 0, red, NVN_CLEAR_COLOR_MASK_RGBA);
        CHECK(own::put_mark(cb, own::Mark::Finished, graph) && own::put_mark(cb, own::Mark::Place, graph, r.scene()));
        handles[i] = api.nvnCommandBufferEndRecording(c);
        REQUIRE(r.frame());
        api.nvnQueueSubmitCommands(r.app.queue.get(), 1, &handles[i]);   // its marks are met here
        r.app.finish();
    }
    for (int i = 0; i < 2; ++i) {
        for (int k = 0; k < 2; ++k) REQUIRE(r.frame());
        CHECK(r.ours() && r.alone);
        Only::How how;
        how.again = static_cast<int>(own::View::Own);
        how.other = handles[i];
        REQUIRE(r.frame(how));
        CHECK_EQ(r.did_again.again, 2u);
        CHECK(r.alone);
        CHECK_EQ(r.alone_again, i == 0);
    }
}

// A graphics card on which ours cannot start: the game's picture stays, whatever else is set, nobody reads scenes for ours any more, nothing is left
// behind, and a later start works.
NXTEST(a_card_that_cannot_have_ours) {
    struct Card { ~Card() { own::card_for_test = nullptr; } } const back;
    const auto live = [] {
        return std::array<int64_t, 8>{vk_gauge_images().get(), vk_gauge_samplers().get(), vk_gauge_shader_modules().get(), vk_gauge_pipelines().get(),
                                      vk_gauge_pipeline_layouts().get(), vk_gauge_descriptor_set_layouts().get(), vk_gauge_descriptor_pools().get(),
                                      vk_gauge_descriptor_sets().get()};
    };
    for (const bool only : {false, true}) {
        own::card_for_test = [](own::Card& c) {
            c.limits.maxPerStageDescriptorSamplers = 64;
            c.can.descriptorBindingSampledImageUpdateAfterBind = VK_FALSE;
            c.limits.maxBoundDescriptorSets = 4;
        };
        const uint32_t made = own::pipeline_counts().made;
        Only r;
        r.card = only ? Only::HasRefused : Only::Cannot;
        REQUIRE(r.begin(NVN_FORMAT_RGBA8, only));
        std::array<int64_t, 8> before{};
        for (int start = 0; start < 2; ++start) {
            for (int i = 0; i < 4; ++i) {
                const uint32_t n = own::frame_number();
                REQUIRE(r.frame());
                CHECK(r.theirs());
                CHECK_EQ(r.did.passes, 0u);
                if (!i && start) CHECK(own::shown_in(n) == own::Shown::NotDrawn);   // the first start began before the first frame
                CHECK(!own::wanted() && own::view() == own::View::Game);
                CHECK(own::start_problem() && std::strstr(own::start_problem(), "lacks a feature") && own::refused_for_good());
                CHECK(own::last_not_made().empty() && own::pipeline_counts().made == made);   // nothing was asked of the driver
                CHECK(!own::scene_unneeded());
                own::set_view(own::View::Own);       // the key changes nothing now
            }
            r.app.dev->wait_idle();
            nvn::be::gpu::own_shutdown();
            CHECK(own::wanted() && own::view() == own::View::Own);
            CHECK(!own::start_problem());
            if (start) CHECK(live() == before);
            before = live();
        }
        own::card_for_test = nullptr;
        for (int i = 0; i < 3; ++i) REQUIRE(r.frame());
        CHECK(r.ours());
        CHECK_EQ(r.did.passes, only ? 1u : 0u);
    }
}

#ifdef NXRT_TEST_GAME_REGISTER
// The game's passes are left out while such a camera goes on, and called again in the very frame in which it leaps.
NXTEST(a_leap_calls_the_games_scene_again) {
    Only r;
    REQUIRE(r.begin());
    games::ObeliskChamber::own_read::MarkedView v;
    games::ObeliskChamber::own_graph::Stretch stretch;
    v.said = true;
    const auto unneeded = [&] {              // as the graph's start asks, before the reading of that frame
        const uint32_t n = own::frame_number();
        const auto start = v.start();
        const bool is = own::scene_unneeded_since(stretch.goes_on(start.view, start.anew, n));
        v.read(n);
        CHECK(r.frame());
        return is;
    };
    const auto settles = [&] {
        for (int i = 0; i < 10; ++i)
            if (unneeded()) return true;
        return false;
    };
    CHECK(settles() && unneeded());
    v.eye[0] += 10;
    CHECK(!unneeded());
    CHECK(settles() && unneeded());
    v.roll += 0.5f;
    CHECK(!unneeded());
}
#endif

// The game's passes were not even called: every frame is ours, or shows our last picture, until the game's side has them called again.
NXTEST(a_scene_that_was_not_called) {
    Only r;
    REQUIRE(r.begin());
    Only::How none;
    none.not_called = true;
    const auto settle = [&] {
        const int n = r.frames_until(own::scene_unneeded);
        CHECK(n >= 0);
        return n;
    };
    CHECK(!own::scene_unneeded());
    REQUIRE(r.frame());
    CHECK(r.ours());
    CHECK(!own::scene_unneeded());           // the game's scene was still drawn under it
    CHECK_EQ(settle(), 0);
    const uint32_t said = nvn::be::gpu::own_missed().times;
    for (int i = 0; i < 6; ++i) {
        const uint32_t before = own::frame_number();
        none.behind = i == 5;
        REQUIRE(r.frame(none));
        CHECK_EQ(own::frame_number(), before + 1 + none.behind);
        CHECK(own::scene_unneeded_since(before - 1) && own::scene_unneeded_since(before) && !own::scene_unneeded_since(before + 1));   // of what comes next nothing was drawn yet
        CHECK(r.ours());
        CHECK_EQ(r.samples, 1ull);           // draws are missing, so nothing counts as hidden
        CHECK(own::scene_unneeded());
    }
    none.behind = false;
    CHECK_EQ(nvn::be::gpu::own_missed().times, said);   // nothing was missing
    none.report_later = true;
    REQUIRE(r.frame(none));
    CHECK_EQ(r.samples, 1ull);
    none.report_later = false;
    none.late = true;
    for (int i = 0; i < 3; ++i) {
        REQUIRE(r.frame(i == 2 ? nullptr : r.scene(), none));
        CHECK(r.ours());                     // the third has no scene: our last picture
        CHECK_EQ(own::scene_unneeded(), i < 2);
    }
    none.late = false;
    settle();
    for (const auto view : {own::View::Own, own::View::Game}) {
        none.again = static_cast<int>(view);
        REQUIRE(r.frame(none));              // there is no scene of the game's to go back to: ours the second time too
        CHECK_EQ(r.did_again.again, 0u);
        CHECK(r.ours());
        own::set_view(own::View::Own);
        settle();
    }
    none.again = -1;

    // Another view: a frame that was recorded before the switch is still ours, and the next one has the game's scene.
    for (const auto view : {own::View::Game, own::View::Split}) {
        own::set_view(view);
        CHECK(!own::scene_unneeded());
        REQUIRE(r.frame(none));
        CHECK(r.ours());
        REQUIRE(r.frame());
        CHECK(is(at(r.px, 48, 40), kRed));
        own::set_view(own::View::Own);
        CHECK(!own::scene_unneeded());       // ours has to go in again first
        settle();
    }

    // Nothing is known of our scene, or our picture has no place. In the first case our last picture could be of another place, but it is better than black. The
    // passes are called again.
    REQUIRE(r.frame(nullptr, none));
    CHECK(r.ours());
    CHECK(!own::scene_unneeded());
    REQUIRE(r.frame(nullptr, {}));
    CHECK(r.theirs());
    CHECK(settle() > 10);
    none.place = false;
    const uint32_t without = own::frame_number();
    REQUIRE(r.frame(none));
    CHECK(r.theirs() && own::shown_in(without) == own::Shown::Nothing);   // the price: this one frame has what the game made without the passes
    REQUIRE(r.frame());
    CHECK(r.ours());
    CHECK(!own::scene_unneeded());
    CHECK(settle() > 10);

    // ... and once such a frame is over, counts are the game's own again: nothing was drawn here.
    none.place = false;
    REQUIRE(r.frame(none));
    Only::How plain;
    plain.finished = plain.place = false;
    plain.calls = true;                      // a frame without a mark that ends it
    for (int i = 0; i < 2; ++i) {
        REQUIRE(r.frame(nullptr, plain));
        CHECK_EQ(r.samples, 0ull);
    }
    none.place = true;
    settle();

    // A scene that cannot be drawn: our last picture, not black. Commands that were thrown away: the game's side is told at once.
    auto empty = std::make_shared<own::FrameScene>(*r.scene());
    auto nothing = std::make_shared<own::Scene>(*empty->world);
    nothing->draws.clear();
    empty->world = nothing;
    REQUIRE(r.frame(empty, none));
    CHECK(r.ours() && !r.black());
    CHECK(!own::scene_unneeded());
    settle();
    CHECK(own::scene_unneeded());
    const uint32_t thrown = own::frame_number() - 1;
    CHECK(own::shown_in(thrown) == own::Shown::Ours);
    nvn::be::gpu::own_discard(1, 1);         // another submission, long ago
    CHECK(own::shown_in(thrown) == own::Shown::Ours);
    settle();
    CHECK(own::scene_unneeded());
    nvn::be::gpu::own_discard(1, ~0ull);
    CHECK(own::shown_in(thrown) == own::Shown::Dropped);
    CHECK(!own::scene_unneeded());
    REQUIRE(r.frame());
    CHECK(r.ours());
    settle();

    // Ground that hides something came up when it was too late to go back. Even a previous picture of ours could show an open map.
    none.forbidden = true;
    const uint32_t hidden = own::frame_number();
    REQUIRE(r.frame(none));
    CHECK(r.black() && own::shown_in(hidden) == own::Shown::Black);
    auto because = [times = nvn::be::gpu::own_missed().times](own::Shown why, nvn::be::gpu::OwnInstead instead, uint32_t more) mutable {
        const nvn::be::gpu::OwnMissed& m = nvn::be::gpu::own_missed();
        return m.why == why && m.instead == instead && m.times == (times += more);
    };
    using nvn::be::gpu::OwnInstead;
    CHECK(because(own::Shown::HiddenGround, OwnInstead::Black, 0));
    CHECK(!own::scene_unneeded());
    none.forbidden = false;
    settle();

    // Ours fails after something else was on the screen: a picture from before, however old, and not black.
    for (const bool gap : {false, true}) {
        if (gap) own::interrupted();
        const uint32_t n = own::frame_number();
        REQUIRE(r.frame(empty, none));
        CHECK(r.ours());
        CHECK(own::shown_in(n) == (gap ? own::Shown::Older : own::Shown::Again));
        settle();                            // and of the frames with a picture nothing is said
        CHECK(because(own::Shown::NotDrawn, gap ? OwnInstead::Older : OwnInstead::Last, 1));
    }
    REQUIRE(r.frame(nullptr, none));
    settle();
    CHECK(because(own::Shown::NotRead, OwnInstead::Older, 1));

    // Or it fails right after a cut, or in another view: the older one as well. A frame that goes on from one that failed too gets our last picture again.
    const auto fails = [&](auto change) {
        auto f = std::make_shared<own::FrameScene>(*r.scene());
        auto w = std::make_shared<own::Scene>(*f->world);
        w->clear_draws = std::exchange(w->draws, {});   // nothing of it can be drawn
        std::copy_n(w->view_projection, 16, w->previous_view_projection);
        w->has_previous = true;
        change(*w);
        f->world = std::move(w);
        const uint32_t n = own::frame_number();
        CHECK(r.frame(f, none));
        return own::shown_in(n);
    };
    const auto moves = [](own::Scene& w) { w.view_projection[3] += 0.25f; };
    const auto moved = [](own::Scene& w) { w.view_projection[3] += 0.5f; w.previous_view_projection[3] += 0.25f; };
    using own::Shown;
    CHECK(fails([](own::Scene&) {}) == Shown::Again && r.ours());
    CHECK(fails(moves) == Shown::Again && r.ours());
    CHECK(fails(moved) == Shown::Again && r.ours());
    settle();
    CHECK(fails([](own::Scene& w) { w.cut = true; }) == Shown::Older && r.ours());
    CHECK(fails([](own::Scene&) {}) == Shown::Older && r.ours());   // the new place has no picture yet
    settle();
    CHECK(fails(moved) == Shown::Older && r.ours());
    settle();
    none.forbidden = true;
    REQUIRE(r.frame(none));
    none.forbidden = false;
    CHECK(r.black());
    CHECK(fails([](own::Scene&) {}) == Shown::Older && r.ours());
    settle();

    // Frames without a scene in between: what was true before them says nothing.
    Only::How film;
    film.read = film.finished = film.place = false;
    for (int i = 0; i < 5; ++i) REQUIRE(r.frame(nullptr, film));
    CHECK(!own::scene_unneeded());
    REQUIRE(r.frame());
    CHECK(r.ours() && !own::scene_unneeded());   // the game's scene was drawn too, in case ours fails
    REQUIRE(r.frame());
    CHECK(own::scene_unneeded());
}

// A loading screen is known by its few draws after a stall. A 3D scene that was left out has few as well, and is none, however few things are in it.
NXTEST(a_scene_that_was_left_out_is_no_loading_screen) {
    Only r;
    REQUIRE(r.begin());
    REQUIRE(r.frames_until(own::scene_unneeded) >= 0);
    for (const bool called : {false, true}) {
        Only::How how;
        how.not_called = !called;
        for (const uint32_t things : {0u, 2u, 60u}) {
            auto f = std::make_shared<own::FrameScene>(*r.scene());
            auto w = std::make_shared<own::Scene>(*f->world);
            w->objects = things;
            f->world = std::move(w);
            std::this_thread::sleep_for(std::chrono::milliseconds(120));   // the stall
            for (int i = 0; i < 6; ++i) {
                const uint64_t n = nvn::be::gpu::counters().presents.load();
                CHECK(r.frame(f, how) && r.ours());
                CHECK(!frame_limiter_unpaced());
                CHECK_EQ(nvn::be::gpu::own_new_picture_at(), n + 1);
            }
        }
    }
}

NXTEST(resize_with_two_omitted_scenes_in_flight) {
    Only r;
    REQUIRE(r.begin());
    REQUIRE(r.frames_until(own::scene_unneeded) >= 0);
    Only::How first, second;
    first.not_called = second.not_called = true;
    first.queued = own::new_graph_frame();
    own::frame_asked();
    second.queued = own::new_graph_frame();
    own::size_changes();
    CHECK(!own::scene_unneeded());
    REQUIRE(r.frame(r.scene(), first));
    CHECK(r.ours() && !own::scene_unneeded());
    const auto before = r.px;
    auto failed = std::make_shared<own::FrameScene>(*r.scene());
    auto w = std::make_shared<own::Scene>(*failed->world);
    w->clear_draws = std::exchange(w->draws, {});
    failed->world = w;
    REQUIRE(r.frame(failed, second));
    CHECK(own::shown_in(second.queued->frame) == own::Shown::Again && r.px == before);
    CHECK(!own::scene_unneeded());
    REQUIRE(r.frame());
    CHECK_EQ(r.did.passes, 0u);
    REQUIRE(r.frames_until(own::scene_unneeded) >= 0);
    own::size_changes();
    REQUIRE(r.frame());
    CHECK_EQ(r.did.passes, 0u);
    REQUIRE(r.frames_until(own::scene_unneeded) >= 0);
    REQUIRE(r.frame(r.scene(kW / 2, kH / 2), {}));
    CHECK(r.ours() && !own::scene_unneeded());
    CHECK_EQ(r.did.passes, 0u);
}

// Only a new picture of ours says that there is a scene. One that was up before, one that never ran and one shown once more do not, so a load under
// them is as fast as ever. The rule looks at a present when the next submission begins.
NXTEST(a_load_without_a_new_picture_of_ours_is_still_one) {
    using own::Shown;
    Only r;
    REQUIRE(r.begin());
    REQUIRE(r.frames_until(own::scene_unneeded) >= 0);
    Only::How film;
    film.read = film.finished = film.place = false;
    const auto quiet = [] { std::this_thread::sleep_for(std::chrono::milliseconds(120)); };
    const auto presents = [] { return nvn::be::gpu::counters().presents.load(); };
    const auto scene_again = [&] {
        for (int i = 0; i < 4; ++i) CHECK(r.frame() && r.ours());
        CHECK(!frame_limiter_unpaced());
    };

    // A loading screen: 3 frames, each looked at by the one after it. One of ours among them holds it up for as long.
    quiet();
    for (int i = 0; i < 4; ++i) { CHECK(!frame_limiter_unpaced()); CHECK(r.frame(nullptr, film)); }
    CHECK(frame_limiter_unpaced());
    CHECK(r.frame() && r.ours());
    CHECK(frame_limiter_unpaced());
    for (int i = 0; i < 3; ++i) { CHECK(r.frame(nullptr, film)); CHECK(!frame_limiter_unpaced()); }
    CHECK(r.frame(nullptr, film));
    CHECK(frame_limiter_unpaced());
    scene_again();

    // Our picture is kept up while the game holds its last one.
    const auto held = std::make_shared<own::FrameScene>();
    held->held = true;
    const uint64_t last = nvn::be::gpu::own_new_picture_at();
    CHECK_EQ(last, presents());
    quiet();
    for (int i = 0; i < 4; ++i) {
        const uint32_t n = own::frame_number();
        CHECK(r.frame(held, Only::How{}));
        CHECK_MSG(own::shown_in(n) == Shown::Kept, own::shown_name(own::shown_in(n)));
    }
    CHECK(frame_limiter_unpaced());
    CHECK_EQ(nvn::be::gpu::own_new_picture_at(), last);
    scene_again();

    // Its submission is thrown away after it went in.
    const uint64_t before = nvn::be::gpu::own_new_picture_at();
    Only::How thrown;
    thrown.thrown = nvn::be::gpu::own_place_throws_for_test = true;
    const uint32_t n = own::frame_number();
    CHECK(r.frame(thrown));
    CHECK(own::shown_in(n) == Shown::Dropped);
    CHECK_EQ(nvn::be::gpu::own_new_picture_at(), before);
    scene_again();

    // Two presents before the next submission: the one with our picture counts for both. The second and one shown again are none.
    const uint64_t with = presents() + 1;
    CHECK(r.frame() && r.ours());
    r.app.api.nvnQueuePresentTexture(r.app.queue.get(), r.app.window.get(), r.app.acquire());
    r.app.finish();
    CHECK_EQ(presents(), with + 1);
    CHECK_EQ(nvn::be::gpu::own_new_picture_at(), with);
    quiet();
    nvn::be::gpu::present_again();
    r.app.finish();
    CHECK_EQ(presents(), with + 1);
    CHECK_EQ(nvn::be::gpu::own_new_picture_at(), with);
    for (int i = 0; i < 3; ++i) { CHECK(r.frame(nullptr, film)); CHECK(!frame_limiter_unpaced()); }   // the pair with ours in it, and 2 of the film
    CHECK(r.frame(nullptr, film));
    CHECK(frame_limiter_unpaced());
}

// Frames whose scene is in no recording are under way when one of them is lost or thrown away. The camera moves, as it does in the game. The next one that fails gets our
// last picture all the same, as long as that is of the same place and it is certain that it is there.
NXTEST(scenes_that_were_not_called_and_the_one_before_is_gone) {
    using own::Shown;
    Only r;
    REQUIRE(r.begin());
    float at = 0, step = 0;                  // the camera
    enum class Draws { Yes, No };
    const auto scene = [&](Draws draws, uint64_t view, bool cut) {
        auto f = std::make_shared<own::FrameScene>(*r.scene());
        auto w = std::make_shared<own::Scene>(*f->world);
        w->view_id = view;
        w->cut = cut;
        std::copy_n(w->view_projection, 16, w->previous_view_projection);
        w->has_previous = true;
        w->previous_view_projection[3] += at;
        w->view_projection[3] += at += step;
        if (draws == Draws::No) w->clear_draws = std::exchange(w->draws, {});
        f->world = std::move(w);
        return f;
    };
    Only::How none;
    none.not_called = true;
    const auto frame = [&](std::shared_ptr<const own::FrameScene> s) {
        const uint32_t n = own::frame_number();
        CHECK(r.frame(std::move(s), none));
        return own::shown_in(n);
    };
    const auto good = [&](uint64_t view = 7, bool cut = false) { return frame(scene(Draws::Yes, view, cut)); };
    const auto fails = [&](uint64_t view = 7) { return frame(scene(Draws::No, view, false)); };
    const auto lost = [&](uint64_t view = 7, bool cut = false, bool anew = false) { at += step; return frame(lost_scene(view, cut, anew)); };   // the camera went on, unseen
    std::vector<uint8_t> last;
    const auto settle = [&] {
        at = step = 0;
        for (int i = 0; i < 80 && !own::scene_unneeded(); ++i) REQUIRE(r.frame(scene(Draws::Yes, 7, false), {}));
        CHECK(own::scene_unneeded());
        step = 0.125f;
        CHECK(good() == Shown::Ours);
        const std::vector<uint8_t> before = r.px;
        CHECK(good() == Shown::Ours && r.px != before);
        last = r.px;
    };

    // Lost, once and twice in a row.
    for (const int times : {0, 1, 2}) {
        settle();
        for (int i = 0; i < times; ++i) CHECK(lost() == Shown::Again && r.px == last);
        CHECK(fails() == Shown::Again && r.px == last);
        CHECK(fails() == Shown::Again && r.px == last);   // and from one that failed it goes on by its camera
    }
    // The lost one said a cut, a new place, or that it is another view, or nothing: it gets the older picture itself, and so does the next one. It makes no difference that the camera
    // stands still. Or the one after it is another view.
    for (const bool still : {false, true})
        for (int k = 0; k < 5; ++k) {
            settle();
            if (still) {
                step = 0;
                CHECK(good() == Shown::Ours && good() == Shown::Ours);
                last = r.px;
            }
            const Shown s = lost(k == 1 ? 8 : k == 2 ? 0 : 7, k == 0, k == 4);
            CHECK(k == 3 ? s == Shown::Again && r.px == last : s == Shown::Older && r.ours());
            CHECK(fails(k == 3 ? 8 : 7) == Shown::Older && r.ours());
            CHECK(fails() == Shown::Older && r.ours());
        }
    // Another view that sees the same thing by the same camera.
    settle();
    step = 0;
    CHECK(good() == Shown::Ours && fails(8) == Shown::Older && r.ours());
    settle();
    CHECK(good(8) == Shown::Ours && fails(8) == Shown::Again && fails() == Shown::Older && r.ours());
    // Nothing is known at all, not even that a scene was lost.
    settle();
    CHECK(frame(nullptr) == Shown::Older && r.ours());
    CHECK(fails() == Shown::Older && r.ours());
    // More of them fail than the renderer has slots, and the picture stays as long as it is of the same time.
    settle();
    for (int i = 0; i < 4; ++i) CHECK(fails() == Shown::Again && r.px == last);
    CHECK(fails() == Shown::Older && r.ours());
    // One that draws again after a lost one is a new last picture.
    settle();
    CHECK(lost() == Shown::Again && good() == Shown::Ours && r.px != last);
    last = r.px;
    CHECK(fails() == Shown::Again && r.px == last);

    // Thrown away with its whole submission: nobody knows what our image holds, so the game's image stays as it is until ours has gone in again.
    const auto thrown = [&] {
        none.thrown = nvn::be::gpu::own_place_throws_for_test = true;
        const Shown s = good();
        none.thrown = false;
        CHECK(!nvn::be::gpu::own_place_throws_for_test && !own::scene_unneeded());
        return s;
    };
    settle();
    CHECK(thrown() == Shown::Dropped);
    for (int i = 0; i < 2; ++i) CHECK(fails() == Shown::Left && r.theirs());
    CHECK(lost() == Shown::Left && r.theirs());
    settle();
    CHECK(thrown() == Shown::Dropped && good() == Shown::Ours && r.px != last);
    last = r.px;
    CHECK(fails() == Shown::Again && r.px == last);
    // The same when it was another submission: it may have begun the picture that a later one finished.
    settle();
    nvn::be::gpu::own_discard(1, 1);
    CHECK(fails() == Shown::Left && r.theirs());
    // As after a submission that the card did not take: no slot is free, so nothing is drawn at all.
    const auto no_slot = [&] {
        nvn::be::gpu::own_no_slot_for_test = true;
        const Shown s = good();
        CHECK(!nvn::be::gpu::own_no_slot_for_test);
        return s;
    };
    settle();
    CHECK(no_slot() == Shown::Again && r.px == last);
    settle();
    CHECK(thrown() == Shown::Dropped && no_slot() == Shown::Left && r.theirs());
    // Black is only for an image of the game's that never held anything, and only while there is no picture of ours.
    for (const bool gone : {false, true}) {
        settle();
        auto other = r.app.make_texture_2d(NVN_FORMAT_RGBA8, kW, kH, NVN_TEXTURE_FLAGS_COMPRESSIBLE);
        REQUIRE(other != nullptr);
        std::swap(r.target, other);
        if (gone) nvn::be::gpu::own_discard(1, 1);
        none.clear = false;
        CHECK(fails(8) == (gone ? Shown::Black : Shown::Older) && (gone ? r.black() : r.ours()));
        none.clear = true;
        std::swap(r.target, other);
        r.app.finish();
    }
    // What is said about passes that were not called is not said of a scene that was only left out.
    settle();
    const uint32_t said = nvn::be::gpu::own_missed().times;
    const uint32_t left_out = own::frame_number();
    REQUIRE(r.frame(scene(Draws::No, 7, false), {}));
    CHECK(own::shown_in(left_out) == Shown::Again && r.did.passes == 1 && nvn::be::gpu::own_missed().times == said);
    // The game's picture was up in between.
    settle();
    own::set_view(own::View::Game);
    REQUIRE(r.frame());
    own::set_view(own::View::Own);
    CHECK(fails() == Shown::Older && r.ours());
}

// The same with the game's scene left out: for a scene that was not read it is there, ours stands in over it, and the next one is left out only after ours went in.
NXTEST(our_last_picture_stands_in_without_the_games_scene) {
    using own::Shown;
    Only r;
    REQUIRE(r.begin());
    const auto seen = seen_by(7, r.scene());
    Only::How how;
    const auto settle = [&] { for (int i = 0; i < 80; ++i) { REQUIRE(r.frame(seen, how)); if (r.did.passes) return; } CHECK(false); };
    const auto shows = [&](const Only::How& h) {
        const uint32_t n = own::frame_number();
        CHECK(r.frame(lost_scene(7), h));
        return own::shown_in(n);
    };
    Only::How lost;
    lost.read = false;
    settle();
    for (int i = 0; i < 2; ++i) {
        CHECK(shows(lost) == Shown::StoodIn && r.ours());
        CHECK_EQ(r.did.passes, 0u);
        CHECK(!own::scene_unneeded());
    }
    CHECK(shows(lost) == Shown::NotRead && r.theirs());
    settle();
    CHECK(r.ours());
    // After a cut it is the game's picture at once, and the game's passes are needed again.
    settle();
    CHECK(own::scene_unneeded());
    {
        const uint32_t n = own::frame_number();
        REQUIRE(r.frame(lost_scene(7, true), lost));
        CHECK(own::shown_in(n) == Shown::NotRead && r.theirs() && !own::scene_unneeded());
    }
    settle();
    // A graph that was taken back, and ground that must not be seen: that is the game's on purpose.
    lost.refused = true;
    CHECK(shows(lost) == Shown::Refused && r.theirs());
    lost.refused = false;
    settle();
    lost.forbidden = true;
    CHECK(shows(lost) == Shown::NotRead && r.theirs());
    lost.forbidden = false;
    settle();
    lost.finished = false;
    CHECK(shows(lost) == Shown::NoTarget && r.theirs());
}

// As if [gfx] own_reading_thread were on.
struct WithThread {
    WithThread() { own::detail::g_reading_mode = own::ReadingMode::Thread; }
    ~WithThread() { own::detail::g_reading_mode = own::ReadingMode::Off; }
};

// [gfx] own_reading_thread: the scene is only promised when the graph is recorded. The render thread waits for it at the graph's first mark, so everything is as if
// it had been read before, and a scene that comes to nothing is never drawn in part.
NXTEST(a_scene_that_another_thread_reads) {
    Only r;
    REQUIRE(r.begin());
    const WithThread on;
    const auto reads = [&](std::shared_ptr<const own::FrameScene> s) { return [w = s->world] { own::publish(w); }; };
    const auto nothing = [] {};
    Only::How how;
    how.apart = reads(r.scene());
    REQUIRE(r.frame(how));
    CHECK(r.ours());
    CHECK_EQ(r.did.passes, 0u);
    for (int i = 0; i < 3; ++i) {
        REQUIRE(r.frame(how));
        CHECK(r.ours());
        CHECK_EQ(r.did.passes, 1u);          // the first mark knew the scene
    }

    // It takes long: the render thread waits, and shows neither an older scene nor the game's.
    std::atomic<bool> begun{false}, go{false}, published{false};
    how.apart = [&, read = reads(r.scene())] {
        begun = true;
        go.wait(false);
        read();
        published = true;
    };
    std::thread later([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        CHECK(begun && !published);
        go = true;
        go.notify_all();
    });
    const uint32_t slow = own::frame_number();
    CHECK(r.frame(how));
    later.join();
    CHECK(published && r.ours() && own::shown_in(slow) == own::Shown::Ours);
    CHECK_EQ(r.did.passes, 1u);

    // It cannot be read: the game's scene is there, because nothing of it was left out.
    how.apart = nothing;
    const uint32_t none = own::frame_number();
    REQUIRE(r.frame(how));
    CHECK(r.theirs() && own::shown_in(none) == own::Shown::NotRead);
    CHECK_EQ(r.did.passes, 0u);
    // The marks of its view were read, and nothing else: our last picture stands in.
    for (int i = 0; i < 2; ++i) {
        how.apart = reads(seen_by(7, r.scene()));
        REQUIRE(r.frame(how));
        CHECK(r.ours());
    }
    how.apart = [] { own::publish_lost(lost_scene(7)->lost); };
    const uint32_t lost = own::frame_number();
    REQUIRE(r.frame(how));
    CHECK(r.ours() && own::shown_in(lost) == own::Shown::StoodIn);
    CHECK_EQ(r.did.passes, 0u);
    how.apart = [] { own::publish(std::make_shared<own::Scene>()); };
    const uint32_t empty = own::frame_number();
    REQUIRE(r.frame(how));
    CHECK(r.theirs() && own::shown_in(empty) == own::Shown::Empty);
    // Memory runs out in the middle: what was published before that does not count.
    how.apart = [read = reads(r.scene())] { read(); throw std::bad_alloc(); };
    REQUIRE(r.frame(how));
    CHECK(r.theirs());

    // A part of the graph is submitted while the game still records it: nothing is left out then, but it gets our picture.
    how = {};
    REQUIRE(r.frame());
    REQUIRE(r.frame());
    CHECK(r.ours());
    CHECK_EQ(r.did.passes, 1u);
    how.apart = reads(r.scene());
    how.closed = false;
    REQUIRE(r.frame(how));
    CHECK(r.ours());
    CHECK_EQ(r.did.passes, 0u);

    // The game's passes were not even called and the scene is lost: our last picture, also after an interruption or when nothing is said of its view.
    const auto settle = [&] {
        CHECK(r.frames_until(own::scene_unneeded) >= 0);
    };
    for (int k = 0; k < 3; ++k) {
        settle();
        how = {};
        how.not_called = true;
        REQUIRE(r.frame(seen_by(7, r.scene()), how));
        CHECK(r.ours() && own::scene_unneeded());
        if (k == 1) own::interrupted();
        how.apart = nothing;
        if (k < 2) how.apart = [] { own::publish_lost(lost_scene(7)->lost); };
        const uint32_t n = own::frame_number();
        REQUIRE(r.frame(how));
        CHECK(r.ours());
        CHECK(own::shown_in(n) == (k ? own::Shown::Older : own::Shown::Again));
    }
    settle();
    how.apart = reads(r.scene());
    REQUIRE(r.frame(how));
    CHECK(r.ours() && own::scene_unneeded());
    // Another picture's size, and markers' place, come with the scene.
    how = {};
    how.apart = reads(r.scene(3 * kW, 2 * kH));
    const uint32_t shape = own::frame_number();
    REQUIRE(r.frame(how));
    CHECK(r.theirs() && own::shown_in(shape) == own::Shown::OtherShape);
}

// Whether it comes true within ten seconds.
template<class F> bool in_time(F done) {
    for (const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(10); !done(); std::this_thread::sleep_for(std::chrono::milliseconds(1)))
        if (std::chrono::steady_clock::now() > end) return false;
    return true;
}

// The window is minimised: the game goes on, and nothing of its frames is presented. Scenes are read and drawn as before, so the first picture after it is ours.
// A graph that is recorded and never submitted leaves its promise behind. The present waits for that reading all the same, though it shows nothing.
NXTEST(a_window_that_is_minimised) {
    Only r;
    REQUIRE(r.begin());
    const WithThread on;
    Only::How how;
    how.apart = [w = r.scene()->world] { own::publish(w); };
    for (int i = 0; i < 3; ++i) REQUIRE(r.frame(how));
    CHECK(r.ours());
    CHECK_EQ(r.did.passes, 1u);
    REQUIRE(r.app.rend->resize_headless(0, 0));
    const uint64_t skipped = r.app.rend->stats().skipped;
    for (int i = 0; i < 5; ++i) {
        const uint32_t n = own::frame_number();
        CHECK(!r.frame(how));
        CHECK(own::shown_in(n) == own::Shown::Ours);
        CHECK_EQ(r.did.passes, 1u);
        CHECK_EQ(nvn::be::gpu::own_new_picture_at(), nvn::be::gpu::counters().presents.load());   // there is a scene: no loading screen
    }
    CHECK_EQ(r.app.rend->stats().skipped - skipped, 5ull);
    for (const bool throws : {false, true}) {
        static std::atomic<bool> waits;
        waits = false;
        std::atomic<bool> held{false}, go{false}, back{false};
        const auto graph = own::new_graph_frame();
        const auto reading = own::start_reading([&](own::Reading&) {
            how.apart();
            held = true;
            in_time([&] { return go.load(); });
            if (throws) throw std::bad_alloc();
        });
        REQUIRE(reading);
        own::scene_promised(*graph, reading);
        own::graph_recorded(*graph);
        CHECK(in_time([&] { return held.load(); }));
        own::reading_waits_for_test = [](const char*) { waits = true; };
        std::thread game([&] {
            r.app.api.nvnQueuePresentTexture(r.app.queue.get(), r.app.window.get(), r.app.acquire());
            back = true;
        });
        CHECK(in_time([&] { return waits || back; }));   // a present that does not wait is back without it
        CHECK(waits && !back && !reading->over);
        go = true;
        if (!in_time([&] { return back.load(); })) std::abort();   // it hangs, and so would the join
        game.join();
        own::reading_waits_for_test = nullptr;
        CHECK(reading->over && graph->reading == reading);
        CHECK_EQ(reading->scene.world != nullptr, !throws);
    }
    REQUIRE(r.app.rend->resize_headless(r.app.width, r.app.height));
    REQUIRE(r.frame(how));
    CHECK(r.ours());
}

// The render thread leaves the promise alone while the game may still write it, and takes it once at the latest place.
NXTEST(a_promise_is_kept_until_the_graph_is_recorded) {
    const WithThread on;
    const auto world = [] {
        auto w = std::make_shared<own::Scene>();
        w->draws.resize(2);
        w->width = 7;
        w->height = 5;
        return w;
    };
    for (const bool at_place : {false, true}) {
        const auto graph = own::new_graph_frame();
        const auto reading = own::start_reading([&](own::Reading&) { own::publish(world()); });
        own::scene_promised(*graph, reading);
        nvn::be::gpu::own_settle(*graph, false);
        CHECK(graph->reading == reading && !graph->scene && !graph->read);
        if (!at_place) own::graph_recorded(*graph);
        nvn::be::gpu::own_settle(*graph, at_place);
        CHECK(!graph->reading && graph->read && graph->scene.get() == &reading->scene);
        CHECK(graph->width == 7 && graph->height == 5);
        nvn::be::gpu::own_settle(*graph, at_place);
        CHECK(graph->scene != nullptr);
    }
    own::finish_readings(true);
}

// The alarm for a pass that does more than its code told us: once is enough, and an ordinary one never sets it off.
NXTEST(what_a_pass_does_besides_drawing) {
    Only r;
    REQUIRE(r.begin());
    REQUIRE(r.frame());
    own::PassHabit draws, copies;
    Only::How how;
    how.only_draws = true;
    how.habit = &draws;
    for (uint32_t i = 0; i < 3; ++i) {
        REQUIRE(r.frame(how));
        CHECK_EQ(r.did.passes, 1u);
        CHECK(!draws.more.load());
    }
    how.habit = &copies;
    how.only_draws = false;                  // a buffer copy and a count
    REQUIRE(r.frame(how));
    CHECK(copies.more.load());
    how.only_draws = true;
    REQUIRE(r.frame(how));
    CHECK(copies.more.load());               // once is enough
    how.habit = &draws;
    how.foreign = true;                      // something that is not known
    REQUIRE(r.frame(how));
    CHECK(draws.more.load());
}

// Copies that stay must not read what was to be written by the work that goes: the pass is drawn.
NXTEST(copies_of_a_pass_own_work) {
    Only r;
    REQUIRE(r.begin());
    REQUIRE(r.frame());
    for (int k = 0; k < 2; ++k) {
        Only::How how;
        (k ? how.from_picture : how.dispatch) = true;
        REQUIRE(r.frame(how));
        CHECK_EQ(r.did.passes, 0u);
        CHECK_EQ(r.did.drawn_passes, 1u);
        CHECK(r.ours());                     // the graph still gets our picture
        if (k) CHECK(is(static_cast<const uint8_t*>(r.report.ptr) + 64, kRed));
        REQUIRE(r.frame());
        CHECK_EQ(r.did.passes, 1u);
    }
}

// How much of the buffer a copy into a texture reads: all rows and layers, with or without strides of its own.
NXTEST(uploads_of_what_a_pass_writes) {
    Only r;
    REQUIRE(r.begin());
    REQUIRE(r.make_layered());
    REQUIRE(r.frame());
    struct Case { Only::Upload upload; bool drawn; };
    constexpr Case kCases[] = {{{0, 0, 128}, true},   {{0, 0, 640}, true},     {{0, 0, 768}, false},        // 32 bytes a row, 256 a layer
                               {{64, 0, 1280}, true}, {{64, 0, 1536}, false},
                               {{0, 1024, 2048}, true}, {{0, 1024, 2304}, false}, {{64, 1024, 2304}, true}, {{64, 1024, 2560}, false}};
    for (const Case& k : kCases) {
        Only::How how;
        how.upload = &k.upload;
        REQUIRE(r.frame(how));
        CHECK_EQ(r.did.passes, k.drawn ? 0u : 1u);
        CHECK_EQ(r.did.drawn_passes, k.drawn ? 1u : 0u);
        CHECK(r.ours());
    }
}

// The count starts in a pass that is left out and is reported after it: seen. The next count that is whole is a real one.
NXTEST(a_count_across_the_end_of_a_pass) {
    Only r;
    REQUIRE(r.begin());
    Only::How how;
    how.report_later = true;
    REQUIRE(r.frame(how));
    CHECK_EQ(r.did.passes, 0u);
    CHECK_EQ(r.samples, 0ull);
    REQUIRE(r.frame(how));
    CHECK_EQ(r.did.passes, 1u);
    CHECK_EQ(r.samples, 1ull);
    own::set_view(own::View::Game);
    REQUIRE(r.frame(how));
    CHECK_EQ(r.samples, 0ull);
}

// At the deepest place where a recording still runs there is no room for one more.
NXTEST(recordings_in_recordings) {
    Only r;
    REQUIRE(r.begin());
    REQUIRE(r.frame());
    constexpr int kDeepest = nvn::be::kMaxCallDepth;
    for (const int nest : {1, kDeepest - 1, kDeepest}) {
        Only::How how;
        how.nest = nest;
        REQUIRE(r.frame(how));               // it checks that the pass's copy arrived
        CHECK_EQ(r.did.passes, nest < kDeepest ? 1u : 0u);
        CHECK_EQ(r.did.drawn_passes, nest < kDeepest ? 0u : 1u);
        CHECK(r.ours());
    }
}

// Two graphs whose recordings are submitted in turns: A's scene pass, all of B, A's end. A left its scene out first, so the frame's picture is
// A's, and B keeps the game's.
NXTEST(two_graphs_at_a_time) {
    Only r;
    REQUIRE(r.begin());
    auto& api = r.app.api;
    auto other = r.app.make_texture_2d(NVN_FORMAT_RGBA8, kW, kH, NVN_TEXTURE_FLAGS_COMPRESSIBLE);
    REQUIRE(other != nullptr);
    std::unique_ptr<App::CmdBuf> parts[3];
    for (auto& p : parts) REQUIRE((p = r.app.make_cmdbuf()) != nullptr);
    const float red[4] = {1, 0, 0, 1};
    using Graph = std::shared_ptr<own::GraphFrame>;
    const auto address = [](NVNcommandBuffer* c) { return reinterpret_cast<uint64_t>(c); };
    const auto pass = [&](NVNcommandBuffer* c, Tex& t, const Graph& g) {
        CHECK(own::put_mark(address(c), own::Mark::SceneBegin, g));
        NVNtexture* to[] = {t.obj.get()};
        api.nvnCommandBufferSetRenderTargets(c, 1, to, nullptr, nullptr, nullptr);
        api.nvnCommandBufferSetScissor(c, 0, 0, kW, kH);
        api.nvnCommandBufferClearColor(c, 0, red, NVN_CLEAR_COLOR_MASK_RGBA);
        CHECK(own::put_mark(address(c), own::Mark::SceneEnd, g));
    };
    const auto end = [&](NVNcommandBuffer* c, Tex& t, const Graph& g) {
        pass(c, t, g);
        CHECK(own::put_mark(address(c), own::Mark::Finished, g) && own::put_mark(address(c), own::Mark::Place, g, r.scene()));
        own::graph_recorded(*g);
    };
    const auto record = [&](size_t part, auto&& f) {
        NVNcommandBuffer* c = parts[part]->obj.get();
        api.nvnCommandBufferBeginRecording(c);
        f(c);
        return api.nvnCommandBufferEndRecording(c);
    };
    const auto submit = [&](NVNcommandHandle h) {
        api.nvnQueueSubmitCommands(r.app.queue.get(), 1, &h);
        r.app.finish();
    };
    // As the game does it: everything is recorded, then it is submitted part by part. A's first half, B, A's second half.
    std::array<NVNcommandHandle, 3> h;
    const auto record_both = [&] {
        const auto a = own::new_graph_frame(), b = own::new_graph_frame();
        own::scene_read(*a);
        own::scene_read(*b);
        h[0] = record(0, [&](NVNcommandBuffer* c) { pass(c, *r.target, a); });
        h[1] = record(1, [&](NVNcommandBuffer* c) { pass(c, *other, b); end(c, *other, b); });
        h[2] = record(2, [&](NVNcommandBuffer* c) { end(c, *r.target, a); });
    };
    // The left half of the window shows A's picture, the right half B's.
    const auto show = [&] {
        const int idx = r.app.acquire();
        NVNcommandBuffer* c = r.cb->obj.get();
        api.nvnCommandBufferBeginRecording(c);
        const NVNcopyRegion left = {0, 0, 0, kW / 2, kH, 1}, right = {kW / 2, 0, 0, kW / 2, kH, 1};
        NVNtexture* w = r.app.window_textures[idx]->obj.get();
        api.nvnCommandBufferCopyTextureToTexture(c, r.target->obj.get(), nullptr, &left, w, nullptr, &left, 0);
        api.nvnCommandBufferCopyTextureToTexture(c, other->obj.get(), nullptr, &right, w, nullptr, &right, 0);
        r.app.end_and_submit(*r.cb);
        r.app.finish();
        return r.app.present_and_capture(idx, &r.px);
    };
    REQUIRE(r.frame());
    own_skipped() = {};
    for (int i = 0; i < 3; ++i) {
        record_both();
        for (const NVNcommandHandle part : h) submit(part);
        REQUIRE(show());
        CHECK(is(at(r.px, 10, 4), kSkyRaw));
        CHECK(is(at(r.px, 48, 40), kRed));
        CHECK_EQ(own_skipped().passes, static_cast<uint32_t>(2 * i + 2));
    }
    // A's end comes a frame late, after B has had that frame's picture: A shows the same one, not black.
    record_both();
    submit(h[0]);
    REQUIRE(show());
    submit(h[1]);
    submit(h[2]);
    REQUIRE(show());
    CHECK(is(at(r.px, 10, 4), kSkyRaw));
    CHECK(is(at(r.px, 48, 40), kSkyRaw));
}

NXTEST(without_the_setting_the_scene_is_drawn) {
    Only r;
    REQUIRE(r.begin(NVN_FORMAT_RGBA8, false));
    for (int i = 0; i < 4; ++i) {
        REQUIRE(r.frame());
        CHECK(r.ours());
        CHECK_EQ(r.did.passes + r.did.drawn_passes, 0u);
        CHECK_EQ(r.samples, 0ull);
    }
}

// A height field supplies the texture number and tag, with no registered sampler.
NXTEST(overhead_without_a_game_sampler) {
    Only r;
    REQUIRE(r.begin());
    CHECK(own::part_enabled("capsules"));
    auto tex = r.app.make_texture_2d(NVN_FORMAT_RGBA8, 16, 16);
    REQUIRE(tex != nullptr);
    std::memset(tex->pool->base() + tex->offset, 255, tex->size);
    nvn::be::GuestHeader header;
    std::memcpy(&header, tex->obj.get(), sizeof header);
    const uint64_t handle = uint64_t{own::texture_tag(reinterpret_cast<uint64_t>(header.host))} << 32 | static_cast<uint32_t>(tex->id);
    auto f = std::make_shared<own::FrameScene>(*r.scene());
    auto s = std::make_shared<own::Scene>(*f->world);
    f->world = s;
    const float projection[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0.1f, 0, 0, -1, 1};
    std::copy_n(projection, 16, s->view_projection);
    s->instances[0].world[11] = 0;
    auto& b = s->surfaces.baked;
    b.uv[2] = b.uv[3] = 0.5f;
    b.rate[0] = b.scale = b.power = 1;
    b.threshold[0] = -1;
    s->surfaces.corners.direct = 1;
    uint8_t before = 0;
    for (int pass = 0; pass < 3; ++pass) {
        b.texture = pass == 1 ? handle : handle ^ (uint64_t{1} << 32);
        uint32_t uploads = 0;
        for (int i = 0; i < 3; ++i) {
            REQUIRE(r.frame(f, {}));
            uploads += r.did.textures;
        }
        const auto value = at(r.px, 10, 40)[0];
        std::printf("    height field %d: red %u, uploads %u\n", pass, unsigned(value), uploads);
        if (!pass) before = value;
        CHECK_EQ(uploads, pass == 1 ? 1u : 0u);
        if (pass == 1) CHECK(value + 5 < before);
        else CHECK_EQ(value, before);
    }
}

// Real pools: the cover's noise field has a texture number and tag but no game sampler.
NXTEST(hidden_ground_pattern) {
    Only r;
    // No temporal jitter between the reference picture and the pictures with the game's scene left out.
    config_set("gfx", "own_renderer_parts", "world,surfaces,cover");
    const bool made = r.begin();
    config_set("gfx", "own_renderer_parts", "all");
    REQUIRE(made);
    auto tex = r.app.make_texture_2d(NVN_FORMAT_RGBA8, 16, 16);
    REQUIRE(tex != nullptr);
    std::memset(tex->pool->base() + tex->offset, 255, tex->size);
    nvn::be::GuestHeader header;
    std::memcpy(&header, tex->obj.get(), sizeof header);
    auto f = std::make_shared<own::FrameScene>(*r.scene());
    auto s = std::make_shared<own::Scene>(*f->world);
    f->world = s;
    const float projection[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0.1f, 0, 0, -1, 1};
    std::copy_n(projection, 16, s->view_projection);
    s->instances.front().world[11] = 0;
    auto view = std::make_shared<own::Sight>();
    s->sight = view;
    view->battle = std::make_shared<own::SightBattle>();
    view->owner = 1;
    view->pattern = uint64_t{own::texture_tag(reinterpret_cast<uint64_t>(header.host))} << 32 | static_cast<uint32_t>(tex->id);
    view->cell = view->scale = view->weight = view->opacity = view->colour[1] = 1;
    view->low = 1;
    view->high = 2;
    view->covered.fill(255);
    s->view_id = 9;
    Only::How how;
    how.keep_scene = true;
    uint32_t uploads = 0;
    for (int i = 0; i < 3; ++i) {
        view->frame = own::frame_number();
        REQUIRE(r.frame(f, how));
        uploads += r.did.textures;
        CHECK_EQ(r.did.passes, 0u);
    }
    CHECK_EQ(uploads, 1u);
    CHECK(!view->battle->refused.load());
    const uint8_t* p = at(r.px, 10, 40);
    CHECK(p[0] <= 2 && p[1] > 100 && p[2] <= 2);
    const auto both = r.px;
    how.keep_scene = false;
    how.cover_frames = 2;
    const auto covered = [&] {
        view->frame = own::frame_number();
        return r.frame(f, how);
    };
    for (int i = 0; i < 4; ++i) {
        REQUIRE(covered());
        CHECK_EQ(r.did.passes, i < 2 ? 0u : 1u);
        CHECK(r.px == both);
    }
    // A cut in this same view starts a new run with the cut frame itself.
    for (int i = 0; i < 3; ++i) {
        s->cut = i == 0;
        REQUIRE(covered());
        CHECK_EQ(r.did.passes, i < 2 ? 0u : 1u);
    }
    own::set_view(own::View::Split);
    REQUIRE(covered());
    CHECK_EQ(r.did.passes, 0u);
    own::set_view(own::View::Game);
    REQUIRE(covered());
    CHECK(r.theirs() && !r.did.passes);
    own::set_view(own::View::Own);
    for (int i = 0; i < 3; ++i) {
        REQUIRE(covered());
        CHECK_EQ(r.did.passes, i < 2 ? 0u : 1u);
    }
    // The menu first softens a covered picture with both scenes drawn, then holds it.
    how.cover_frames = 0;
    REQUIRE(covered());
    CHECK_EQ(r.did.passes, 0u);
    CHECK(r.px == both);
    const auto held = std::make_shared<own::FrameScene>();
    held->held = true;
    for (int i = 0; i < 3; ++i) {
        const uint32_t frame = own::frame_number();
        REQUIRE(r.frame(held, how));
        CHECK(own::shown_in(frame) == own::Shown::Kept);
        CHECK(r.px == both);
    }
    // Neither the blur nor the held pictures count towards the next omission.
    how.cover_frames = 2;
    for (int i = 0; i < 3; ++i) {
        REQUIRE(covered());
        CHECK_EQ(r.did.passes, i < 2 ? 0u : 1u);
        CHECK(r.px == both);
    }
    // The map was open last frame. It closes just when ours loses its slot, after the game scene has gone.
    view->covered.fill(0);
    REQUIRE(covered());
    CHECK_EQ(r.did.passes, 1u);
    CHECK(r.px != both && !r.theirs());
    view->covered.fill(255);
    nvn::be::gpu::own_no_slot_for_test = true;
    how.withhold = true;
    REQUIRE(covered());
    CHECK_EQ(r.did.passes, 1u);
    CHECK(own::shown_in(view->frame) == own::Shown::Dropped);
    how.withhold = false;
    REQUIRE(covered());
    CHECK_EQ(r.did.passes, 0u);
    CHECK(r.px == both);
    // A number reused for another texture is unsafe even when the old one is still cached.
    // Recovering the original tag must not switch back in the middle of a battle.
    const auto pattern = view->pattern;
    for (auto id : {pattern ^ (uint64_t{1} << 32), pattern}) {
        view->pattern = id;
        REQUIRE(covered());
        CHECK(view->battle->refused.load());
        CHECK(r.theirs());
        CHECK_EQ(r.did.passes, 0u);
    }
}

// A place that is only a backdrop picture behind the people: ours with the picture, the game's as long as it is not there.
NXTEST(a_backdrop_without_its_picture) {
    using own::Shown;
    Only r;
    REQUIRE(r.begin());
    auto tex = r.app.make_texture_2d(NVN_FORMAT_RGBA8, 16, 16);
    REQUIRE(tex != nullptr);
    for (size_t i = 0; i < tex->size; i += 4) {
        const uint8_t green[4] = {0, 255, 0, 255};
        std::memcpy(tex->pool->base() + tex->offset + i, green, 4);
    }
    nvn::be::GuestHeader header;
    std::memcpy(&header, tex->obj.get(), sizeof header);
    const uint64_t there = (r.app.texture_handle(tex->id, r.app.make_nearest_sampler()) & 0xffffffffu) |
                           uint64_t{own::texture_tag(reinterpret_cast<uint64_t>(header.host))} << 32;
    const uint64_t gone = there ^ uint64_t{1} << 40;     // that image is not the game's any more
    const auto backdrop = [&](uint64_t picture) {
        auto f = std::make_shared<own::FrameScene>(*r.scene());
        auto w = std::make_shared<own::Scene>(*f->world);
        w->clear_draws = std::exchange(w->draws, {});
        w->materials.assign(1, {});
        w->materials[0].two_sided = true;
        own::ClearLook l;
        l.material = 0;
        l.kind = own::ClearLook::Kind::Picture;
        l.picture = picture;
        l.level = 1000;
        w->clear_looks.assign(1, l);
        const float camera[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0.1f, 0, 0, -1, 0};   // with perspective, depth reversed
        std::copy_n(camera, 16, w->view_projection);
        for (own::Instance& i : w->instances) {
            i.material_index = 0;
            i.world[11] = -1;
        }
        f->world = std::move(w);
        return f;
    };
    const auto frame = [&](uint64_t picture) {
        const uint32_t n = own::frame_number();
        CHECK(r.frame(backdrop(picture), {}));
        return own::shown_in(n);
    };
    for (const uint64_t missing : {gone, uint64_t{0}}) CHECK(frame(missing) == Shown::NotDrawn && r.theirs());
    Shown last = Shown::Nothing;
    for (int i = 0; i < 4; ++i) last = frame(there);
    std::printf("    %s, %d %d %d\n", own::shown_name(last), at(r.px, 10, 40)[0], at(r.px, 10, 40)[1], at(r.px, 10, 40)[2]);
    CHECK(last == Shown::Ours && at(r.px, 10, 40)[1] > at(r.px, 10, 40)[0] + 40);
    CHECK_EQ(r.did.passes, 0u);              // for a while after a failure
    CHECK(frame(gone) == Shown::NotDrawn && r.theirs());
}

// A texture that only our scene uses: nobody else uploads it any more.
NXTEST(our_textures_are_uploaded) {
    for (const bool only : {true, false}) {
        Only r;
        REQUIRE(r.begin(NVN_FORMAT_RGBA8, only));
        auto tex = r.app.make_texture_2d(NVN_FORMAT_RGBA8, 16, 16);
        REQUIRE(tex != nullptr);
        for (size_t i = 0; i < tex->size; i += 4) {
            const uint8_t green[4] = {0, 255, 0, 255};
            std::memcpy(tex->pool->base() + tex->offset + i, green, 4);
        }
        nvn::be::GuestHeader header;
        std::memcpy(&header, tex->obj.get(), sizeof header);
        const uint64_t handle = (r.app.texture_handle(tex->id, r.app.make_nearest_sampler()) & 0xffffffffu) |
                                uint64_t{own::texture_tag(reinterpret_cast<uint64_t>(header.host))} << 32;
        uint32_t uploads = 0;
        for (int i = 0; i < 3; ++i) {
            REQUIRE(r.frame(r.scene(2 * kW, 2 * kH, handle), {}));
            uploads += r.did.textures;
        }
        const uint8_t* p = at(r.px, 10, 40);
        std::printf("    %s: %d %d %d, %u uploads, %u waiting\n", only ? "only ours" : "both", p[0], p[1], p[2], uploads, r.did.textures_waiting);
        CHECK_EQ(p[0] == 0 && p[1] > 0 && p[2] == 0, only);
        CHECK_EQ(uploads, only ? 1u : 0u);
    }
}

NXTEST(a_spent_upload_budget_in_our_scene) {
    Only r;
    REQUIRE(r.begin());
    auto tex = r.app.make_texture_2d(NVN_FORMAT_RGBA8, 16, 16);
    auto asset = r.app.make_texture_2d(NVN_FORMAT_RGBA_DXT1, 16, 16);
    REQUIRE(tex && asset);
    const int sampler = r.app.make_nearest_sampler();
    const auto scene = [&](Tex& image) {
        auto* t = nvn::be::host_of<nvn::be::Texture>(image.obj.get());
        return r.scene(2 * kW, 2 * kH, (r.app.texture_handle(image.id, sampler) & 0xffffffffu) |
                       uint64_t{own::texture_tag(reinterpret_cast<uint64_t>(t))} << 32);
    };
    const auto plain = scene(*tex);
    for (int channel : {0, 1}) {
        for (size_t i = 0; i < tex->size; i += 4) {
            uint8_t color[4] = {0, 0, 0, 255};
            color[channel] = 255;
            std::memcpy(tex->memory() + i, color, 4);
        }
        r.app.api.nvnMemoryPoolFlushMappedRange(tex->pool->obj.get(), static_cast<ptrdiff_t>(tex->offset), tex->size);
        if (channel) nvn::be::gpu::run_on_render_thread(nvn::be::gpu::own_spend_uploads_for_test);
        REQUIRE(r.frame(plain, {}));
        const auto* p = at(r.px, 10, 40);
        CHECK_EQ(std::max_element(p, p + 3) - p, channel);
        CHECK_EQ(r.did.textures_waiting, 0u);
    }
    nvn::be::gpu::run_on_render_thread(nvn::be::gpu::own_spend_uploads_for_test);
    const auto first = scene(*asset);
    REQUIRE(r.frame(first, {}));
    CHECK(r.did.textures_waiting > 0 && !r.did.textures);
    REQUIRE(r.frame(first, {}));
    CHECK(!r.did.textures_waiting && r.did.textures > 0);
}

NXTEST(a_retained_handle_cannot_recreate_a_released_image) {
    Only r;
    REQUIRE(r.begin());
    for (bool cached : {false, true}) {
        auto tex = r.app.make_texture_2d(NVN_FORMAT_RGBA8, 16, 16);
        REQUIRE(tex);
        auto t = nvn::be::Ref<nvn::be::Texture>::share(nvn::be::host_of<nvn::be::Texture>(tex->obj.get()));
        REQUIRE(t);
        const auto handle = (r.app.texture_handle(tex->id, r.app.make_nearest_sampler()) & 0xffffffffu) |
                            uint64_t{own::texture_tag(reinterpret_cast<uint64_t>(t.get()))} << 32;
        const auto scene = r.scene(2 * kW, 2 * kH, handle);
        if (cached) {
            REQUIRE(r.frame(scene, {}));
            REQUIRE(r.frame(scene, {}));
            CHECK(r.did.textures_known > 0);
        }
        r.app.api.nvnTextureFinalize(tex->obj.get());
        REQUIRE(r.frame(scene, {}));
        CHECK(r.did.textures_asked > 0);
        nvn::be::gpu::run_on_render_thread([&] { CHECK(t->released && !t->gpu); });
    }
}

NXTEST(a_coherent_texture_rewritten_every_picture) {
    Only r;
    REQUIRE(r.begin());
    auto tex = r.app.make_texture_2d(NVN_FORMAT_RGBA8, 256, 256);
    REQUIRE(tex);
    auto* t = nvn::be::host_of<nvn::be::Texture>(tex->obj.get());
    REQUIRE(t && t->cpu_coherent);
    const uint64_t handle = (r.app.texture_handle(tex->id, r.app.make_nearest_sampler()) & 0xffffffffu) |
                            uint64_t{own::texture_tag(reinterpret_cast<uint64_t>(t))} << 32;
    const auto scene = r.scene(2 * kW, 2 * kH, handle);
    // The square's vertices import the same pool. Report the first writes explicitly since this pool is outside the watched heap.
    REQUIRE(r.frame(scene, {}));
    const bool stream = config_get_bool("nvn", "tex_stream", true) && config_get_bool("nvn", "gpu_untile", true);
    for (int i = 0; i < 14; ++i) {
        const int channel = i % 3;
        for (size_t j = 0; j < tex->size; j += 4) {
            uint8_t color[] = {0, 0, 0, 255};
            color[channel] = 255;
            std::memcpy(tex->memory() + j, color, 4);
        }
        if (i < 10 || !stream)
            r.app.api.nvnMemoryPoolFlushMappedRange(tex->pool->obj.get(), static_cast<ptrdiff_t>(tex->offset), tex->size);
        const auto before = nvn::be::gpu::tex_write_gen(t);
        REQUIRE(r.frame(scene, {}));
        const auto* p = at(r.px, 10, 40);
        CHECK_EQ(std::max_element(p, p + 3) - p, channel);
        CHECK_EQ(nvn::be::gpu::tex_write_gen(t), before + 1);
    }
    if (!stream) return;
    // A new object takes the same image. Only the second handle is sampled after the next write.
    const size_t end = std::exchange(tex->pool->bump, tex->offset);
    auto other = r.app.make_texture_2d(NVN_FORMAT_RGBA8, 256, 256);
    tex->pool->bump = end;
    REQUIRE(other && other->offset == tex->offset);
    auto* b = nvn::be::host_of<nvn::be::Texture>(other->obj.get());
    REQUIRE(b);
    const uint64_t alias = (r.app.texture_handle(other->id, r.app.make_nearest_sampler()) & 0xffffffffu) |
                           uint64_t{own::texture_tag(reinterpret_cast<uint64_t>(b))} << 32;
    using namespace nvn::be::gpu;
    run_on_render_thread([&] { CHECK(tex_gpu(b) && b->gpu == t->gpu); });
    for (int channel : {2, 0}) {
        for (size_t i = 0; i < tex->size; i += 4) {
            uint8_t color[4] = {0, 0, 0, 255};
            color[channel] = 255;
            std::memcpy(tex->memory() + i, color, 4);
        }
        const auto before = tex_write_gen(b);
        REQUIRE(r.frame(r.scene(2 * kW, 2 * kH, alias), {}));
        const auto* p = at(r.px, 10, 40);
        CHECK_EQ(std::max_element(p, p + 3) - p, channel);
        CHECK_EQ(tex_write_gen(b), before + 1);
        CHECK(!b->cpu_dirty.load() && !t->cpu_dirty.load());
    }
    // A GPU write through B wins over the old red storage, even through A on the next use.
    run_frame_sync([&](nvn::be::gpu::Frame& f) {
        tex_poll_cpu_writes();
        tex_transition(b, f, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        const VkClearColorValue green = {{0, 1, 0, 1}};
        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(f.cb, tex_image(b), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &green, 1, &range);
        tex_mark_gpu_written(b);
    });
    const auto cleared = tex_write_gen(t);
    for (int i = 0; i < 2; ++i) {
        REQUIRE(r.frame(scene, {}));
        const auto* p = at(r.px, 10, 40);
        CHECK_EQ(std::max_element(p, p + 3) - p, 1);
        CHECK_EQ(tex_write_gen(t), cleared);
    }
    // The watch cannot cover this pool. A real CPU change still replaces the GPU clear.
    for (size_t i = 0; i < tex->size; i += 4) {
        const uint8_t blue[4] = {0, 0, 255, 255};
        std::memcpy(tex->memory() + i, blue, 4);
    }
    REQUIRE(r.frame(scene, {}));
    const auto* p = at(r.px, 10, 40);
    CHECK_EQ(std::max_element(p, p + 3) - p, 2);
}

// Where a texture is and how it is read is known from the last picture. What the game changes about it is seen all the same: what it holds, whose its
// number is, and whose its sampler's.
NXTEST(a_texture_that_we_know_changes) {
    Only r;
    REQUIRE(r.begin());
    const auto fill = [](const Tex& tex, std::array<uint8_t, 4> color) {
        for (size_t i = 0; i < tex.size; i += 4) std::memcpy(tex.pool->base() + tex.offset + i, color.data(), 4);
    };
    const auto handle_of = [&](Tex& tex, int sampler) {
        nvn::be::GuestHeader header;
        std::memcpy(&header, tex.obj.get(), sizeof header);
        return (r.app.texture_handle(tex.id, sampler) & 0xffffffffu) | uint64_t{own::texture_tag(reinterpret_cast<uint64_t>(header.host))} << 32;
    };
    constexpr std::array<uint8_t, 4> kRed = {255, 0, 0, 255}, kGreen = {0, 255, 0, 255}, kBlue = {0, 0, 255, 255};
    auto tex = r.app.make_texture_2d(NVN_FORMAT_RGBA8, 16, 16), other = r.app.make_texture_2d(NVN_FORMAT_RGBA8, 16, 16);
    REQUIRE(tex && other);
    fill(*tex, kGreen);
    fill(*other, kBlue);
    const int sampler = r.app.make_nearest_sampler();
    const uint64_t handle = handle_of(*tex, sampler);
    const auto seen = [&](uint64_t h, uint32_t& known) {   // the strongest of red, green and blue
        known = 0;
        for (int i = 0; i < 3; ++i) {
            if (!r.frame(r.scene(2 * kW, 2 * kH, h), {})) return -1;
            known += r.did.textures_known;
        }
        const uint8_t* p = at(r.px, 10, 40);
        std::printf("    %d %d %d, known %u\n", p[0], p[1], p[2], known);
        return static_cast<int>(std::max_element(p, p + 3) - p);
    };
    uint32_t known = 0;
    for (int i = 0; i < 5 && !known; ++i) CHECK_EQ(seen(handle, known), 1);   // its upload can have to wait for a picture or two
    CHECK(known >= 1);
    CHECK_EQ(seen(handle, known), 1);
    CHECK_EQ(known, 3u);
    fill(*tex, kRed);
    r.app.api.nvnMemoryPoolFlushMappedRange(tex->pool->obj.get(), static_cast<ptrdiff_t>(tex->offset), tex->size);
    CHECK_EQ(seen(handle, known), 0);
    CHECK_EQ(known, 3u);                      // the same picture, brought up to date
    // Another number: nothing is asked again. This texture's own, for the same texture: once.
    r.app.api.nvnTexturePoolRegisterTexture(r.app.tex_pool.get(), r.app.next_tex_id++, other->obj.get(), nullptr);
    CHECK_EQ(seen(handle, known), 0);
    CHECK_EQ(known, 3u);
    r.app.api.nvnTexturePoolRegisterTexture(r.app.tex_pool.get(), tex->id, tex->obj.get(), nullptr);
    CHECK_EQ(seen(handle, known), 0);
    CHECK_EQ(known, 2u);
    // Its sampler's number is given again: once.
    const int next = std::exchange(r.app.next_smp_id, sampler);
    CHECK_EQ(r.app.make_nearest_sampler(), sampler);
    r.app.next_smp_id = next;
    CHECK_EQ(seen(handle, known), 0);
    CHECK_EQ(known, 2u);
    // The number goes to the other one: the old name is no longer anybody's.
    r.app.api.nvnTexturePoolRegisterTexture(r.app.tex_pool.get(), tex->id, other->obj.get(), nullptr);
    other->id = tex->id;
    (void)seen(handle, known);
    CHECK_EQ(known, 0u);
    CHECK_EQ(seen(handle_of(*other, sampler), known), 2);
    CHECK_EQ(known, 2u);
    // The display settings change how its sampler reads: once.
    const int sharp = nxrt::gfx::tuning().anisotropy.exchange(8);
    CHECK_EQ(seen(handle_of(*other, sampler), known), 2);
    CHECK_EQ(known, 2u);
    nxrt::gfx::tuning().anisotropy.store(sharp);
    CHECK_EQ(seen(handle_of(*other, sampler), known), 2);
    CHECK_EQ(known, 2u);
    // Its image is made again under the same number: the old view is gone.
    nvn::be::gpu::run_frame_sync([&](nvn::be::gpu::Frame& f) {
        nvn::be::GuestHeader header;
        std::memcpy(&header, other->obj.get(), sizeof header);
        CHECK(nvn::be::gpu::tex_rescale(static_cast<nvn::be::Texture*>(header.host), f, 2.0f, "test"));
    });
    CHECK_EQ(seen(handle_of(*other, sampler), known), 2);
    CHECK_EQ(known, 2u);
    // More than 256 changes: everything is asked again.
    for (int i = 0; i < 300; ++i) r.app.api.nvnTexturePoolRegisterTexture(r.app.tex_pool.get(), r.app.next_tex_id, tex->obj.get(), nullptr);
    ++r.app.next_tex_id;
    CHECK_EQ(seen(handle_of(*other, sampler), known), 2);
    CHECK_EQ(known, 2u);
}

// What leaving out costs the render thread: a pass of 3000 draws with two binds each, against the same frame without them.
NXTEST(cost_of_leaving_out) {
    Only r;
    REQUIRE(r.begin());
    REQUIRE(r.frame());
    double best[2] = {1e9, 1e9};
    for (int i = 0; i < 24; ++i) {
        Only::How how;
        how.draws = i % 2 ? 3000 : 0;
        REQUIRE(r.frame(how));
        CHECK_EQ(r.did.draws, static_cast<uint32_t>(how.draws));
        best[i % 2] = std::min(best[i % 2], static_cast<double>(r.did.ns) * 1e-6);
    }
    std::printf("    9000 records looked through in %.3f ms, an almost empty pass in %.3f ms\n", best[1], best[0]);
}
