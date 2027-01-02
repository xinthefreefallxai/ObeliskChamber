// SPDX-License-Identifier: GPL-3.0-or-later
// NVN scene oracle 1: clears through the NVN API (device, queue, pools, window texture, command buffer), presents and reads the
// frame back. The first end-to-end test of the back end: the pixels must be exactly what the game asked for.
#include "nvn_app.h"
#include "play/play_display.h"
NXTEST_GROUP(gfx_nvn_scene_clear)

using namespace nvnapp;

NXTEST(clear_color_reaches_the_screen) {
    App app;
    App::Opts o;
    o.width = 64;
    o.height = 48;
    REQUIRE(app.init(o));
    auto cb = app.make_cmdbuf();
    REQUIRE(cb != nullptr);
    const int idx = app.acquire();
    REQUIRE(idx >= 0);
    NVNtexture* targets[] = {app.window_textures[idx]->obj.get()};
    app.api.nvnCommandBufferBeginRecording(cb->obj.get());
    app.api.nvnCommandBufferSetRenderTargets(cb->obj.get(), 1, targets, nullptr, nullptr, nullptr);
    app.api.nvnCommandBufferSetViewport(cb->obj.get(), 0, 0, 64, 48);
    app.api.nvnCommandBufferSetScissor(cb->obj.get(), 0, 0, 64, 48);
    const float red[4] = {1.0f, 0.0f, 0.25f, 1.0f};
    app.api.nvnCommandBufferClearColor(cb->obj.get(), 0, red, NVN_CLEAR_COLOR_MASK_RGBA);
    app.end_and_submit(*cb);
    std::vector<uint8_t> px;
    REQUIRE(app.present_and_capture(idx, &px));
    size_t wrong = 0;
    for (size_t i = 0; i < px.size(); i += 4)
        if (px[i] != 255 || px[i + 1] != 0 || std::abs(px[i + 2] - 64) > 1) ++wrong;
    std::printf("    frame %ux%u first pixel %d %d %d %d, %zu of %zu pixels wrong\n", app.width, app.height, px[0], px[1], px[2], px[3], wrong, px.size() / 4);
    CHECK_EQ(wrong, 0u);
    const auto v = app.validation();
    std::printf("    validation: %llu errors, %llu warnings %s\n", static_cast<unsigned long long>(v.errors), static_cast<unsigned long long>(v.warnings), v.first_error.c_str());
    CHECK_EQ(v.errors, 0ull);
    const auto st = nxrt::nvn::backend_stats();
    std::printf("    submits %llu passes %llu clears %llu presents %llu pools %llu\n", static_cast<unsigned long long>(st.submits), static_cast<unsigned long long>(st.passes),
                static_cast<unsigned long long>(st.clears), static_cast<unsigned long long>(st.presents), static_cast<unsigned long long>(st.pools_imported));
    CHECK(st.clears >= 1);
    app.shutdown();
}

// One running backend, both the ordinary present pass and the picture-controls pass.
// A 64x24 crop in a 64x48 window should have 12 black rows on either side when fitted.
NXTEST(keep_aspect_changes_on_the_next_present) {
    App app;
    App::Opts o;
    o.width = 64;
    o.height = 48;
    REQUIRE(app.init(o));
    auto cb = app.make_cmdbuf();
    REQUIRE(cb != nullptr);
    app.api.nvnWindowSetCrop(app.window.get(), 0, 0, 64, 24);
    nxrt::play::DisplaySettings display;
    for (double gamma : {1.0, 1.25}) {
        nxrt::extras::PictureSettings picture;
        picture.gamma = gamma;
        nxrt::extras::set_picture_live(picture);
        for (bool fit : {true, false}) {
            display.keep_aspect = fit;
            nxrt::play::display_tuning(display);
            const int idx = app.acquire();
            REQUIRE(idx >= 0);
            NVNtexture* targets[] = {app.window_textures[idx]->obj.get()};
            auto* cmd = cb->obj.get();
            app.api.nvnCommandBufferBeginRecording(cmd);
            app.api.nvnCommandBufferSetRenderTargets(cmd, 1, targets, nullptr, nullptr, nullptr);
            app.api.nvnCommandBufferSetViewport(cmd, 0, 0, 64, 48);
            app.api.nvnCommandBufferSetScissor(cmd, 0, 0, 64, 48);
            const float white[4] = {1, 1, 1, 1};
            app.api.nvnCommandBufferClearColor(cmd, 0, white, NVN_CLEAR_COLOR_MASK_RGBA);
            app.end_and_submit(*cb);
            std::vector<uint8_t> px;
            REQUIRE(app.present_and_capture(idx, &px));
            REQUIRE(px.size() == 64 * 48 * 4);
            for (int y = 0; y < 48; ++y) {
                const bool bar = fit && (y < 12 || y >= 36);
                CHECK_EQ(px[(y * 64 + 32) * 4], bar ? 0 : 255);
            }
        }
    }
    CHECK_EQ(app.validation().errors, 0ull);
}

// A clear opening a new pass may replace the load only when the entire area is covered.
// Use a second command buffer to ensure the partial clear actually opens its own pass.
NXTEST(partial_opening_clear_preserves_background) {
    App app;
    App::Opts o;
    o.width = 64;
    o.height = 48;
    REQUIRE(app.init(o));
    const int idx = app.acquire();
    REQUIRE(idx >= 0);
    NVNtexture* targets[] = {app.window_textures[idx]->obj.get()};
    auto first = app.make_cmdbuf();
    auto second = app.make_cmdbuf();
    REQUIRE(first && second);
    const float red[4] = {1, 0, 0, 1};
    const float green[4] = {0, 1, 0, 1};
    const float blue[4] = {0, 0, 1, 1};
    for (int i = 0; i < 2; ++i) {
        auto& cb = i ? second : first;
        auto* cmd = cb->obj.get();
        app.api.nvnCommandBufferBeginRecording(cmd);
        app.api.nvnCommandBufferSetRenderTargets(cmd, 1, targets, nullptr, nullptr, nullptr);
        app.api.nvnCommandBufferSetViewport(cmd, 0, 0, 64, 48);
        app.api.nvnCommandBufferSetScissor(cmd, 0, 0, i ? 32 : 64, 48);
        app.api.nvnCommandBufferClearColor(cmd, 0, i ? green : red, NVN_CLEAR_COLOR_MASK_RGBA);
        if (i) {
            app.api.nvnCommandBufferSetScissor(cmd, 0, 0, 16, 48);
            app.api.nvnCommandBufferClearColor(cmd, 0, blue, NVN_CLEAR_COLOR_MASK_RGBA);
        }
        app.end_and_submit(*cb);
        app.finish();
    }
    std::vector<uint8_t> px;
    REQUIRE(app.present_and_capture(idx, &px));
    REQUIRE(px.size() == 64u * 48u * 4u);
    size_t wrong = 0;
    for (size_t i = 0; i < px.size(); i += 4) {
        const size_t x = (i / 4) % 64;
        if (px[i] != (x >= 32 ? 255 : 0) || px[i + 1] != (x >= 16 && x < 32 ? 255 : 0) ||
            px[i + 2] != (x < 16 ? 255 : 0)) ++wrong;
    }
    CHECK_EQ(wrong, 0u);
    CHECK_EQ(app.validation().errors, 0ull);
    app.shutdown();
}
