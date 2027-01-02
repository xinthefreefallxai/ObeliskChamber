// SPDX-License-Identifier: GPL-3.0-or-later
// The sizes reported by the graphics menu and the dynamic resolution method used for Native.

#include "ObeliskChamber_build.h"
#include "ObeliskChamber_game.h"
#include "nxrt/config.h"
#include "nxrt/game.h"
#include "nxrt/memory.h"
#include "nxrt/own_scene.h"
#include "extras/temporal.h"
#include "nvn_own.h"
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <unordered_set>
#include "nvn_gpu_internal.h"
#include "nxrt/gfx_tuning.h"
#include "nxrt/mod_notice.h"
#include "nxrt/nvn_backend.h"
#include "test_platform.h"

NXTEST_GROUP(gfx_resolution)
using namespace nxrt;
using namespace nxrt::games::ObeliskChamber;

NXTEST(fixed_size_and_pool_limit) {
    config_load_string("[gfx]\nown_renderer=1\n[fefw]\noutput=3440x1440\nrender=1920x1080\nrender_ratio=0.67\n");
    auto p = res_preview(true);
    CHECK(p.render_w == 1920 && p.render_h == 1080 && p.mismatch && !p.capped);
    p = res_preview(false);
    CHECK(p.render_w == 1720 && p.render_h == 720 && p.capped && !p.mismatch);
    config_set("fefw", "render", "");
    p = res_preview(true);
    CHECK(p.render_w == 2294 && p.render_h == 960 && !p.mismatch);
    config_set("fefw", "output", "1080p");
    config_set("fefw", "render", "3000x2000");
    p = res_preview(true);
    CHECK(p.render_w == 1920 && p.render_h == 1080 && !p.mismatch);
}

NXTEST(shape_after_rounding_and_clamping) {
    config_load_string("[gfx]\nown_renderer=1\n[fefw]\noutput=1920x1080\nrender=1632x900\n");
    CHECK(!res_preview(true).mismatch);   // the two percent boundary is allowed
    config_set("fefw", "render", "1633x900");
    CHECK(res_preview(true).mismatch);
    config_set("fefw", "render", "1567x900");
    CHECK(res_preview(true).mismatch);
    config_set("fefw", "render", "invalid");
    config_set("fefw", "render_ratio", "0.33");
    config_set("fefw", "output", "5120x1440");
    auto p = res_preview(true);
    CHECK(p.output_w == 3840 && p.output_h == 1080 && p.render_w == 1280 && p.render_h == 360 && !p.mismatch);
    config_set("fefw", "output", "console");
    CHECK(!res_preview(true).output_w);
}

NXTEST(host_scaling_only_for_game) {
    config_load_string("[gfx]\nown_renderer=0\n[fefw]\noutput=1080p\nrender_ratio=1\n[nvn]\ndynres=1\ndynres_host=1\n");
    auto p = res_preview(true);
    CHECK(p.host && p.render_w == 1912 && p.render_h == 1072);
    config_set("nvn", "dynres_host", "0");
    p = res_preview(true);
    CHECK(!p.host && p.render_w == 1920 && p.render_h == 1080);
    config_set("nvn", "dynres_host", "1");
    config_set("gfx", "own_renderer", "1");
    p = res_preview(true);
    CHECK(p.render_w == 1920 && p.render_h == 1080);
    CHECK(!p.host);
    nvn::backend_dynres_enable([](float) {}, p.host);
    CHECK_EQ(nvn::backend_dynres_scale_percent(), 100);
    CHECK(!gfx::tuning().dynres_host_one_mode.load());
    CHECK(gfx::tuning().dynres_host_scale.load() == 0.0f);
    nvn::backend_dynres_on(false);
    CHECK_EQ(nvn::backend_dynres_scale_percent(), 0);
    nvn::backend_dynres_on(true);
    CHECK(!gfx::tuning().dynres_host_one_mode.load());
    CHECK(config_get_bool("nvn", "dynres_host", false));
    nvn::backend_dynres_on(false);
}

NXTEST(console_fixed_shape) {
    config_load_string("[fefw]\noutput=console\nrender=1024x768\n");
    const auto p = res_preview(true);
    CHECK(!p.output_w && p.mismatch && p.render_w == 1024 && p.render_h == 768);
    for (const char* size : {"3440x1440", "2560x1600", "3000x1600"}) {
        config_set("fefw", "render", size);
        const auto clamped = res_preview(true);
        CHECK(clamped.render_w == 2560 && clamped.render_h == 1440 && !clamped.mismatch);
    }
    config_set("fefw", "render", "1280x720");
    CHECK(!res_preview(false).mismatch);
    config_set("fefw", "render", "");
    CHECK(!res_preview(true).mismatch);
}

namespace nxrt::games::ObeliskChamber {
void own_scene_install(uint64_t base);
}

NXTEST(refused_install_keeps_game_scaling) {
    config_load_string("[gfx]\nown_renderer=1\n[nvn]\ndynres=1\ndynres_host=1\n[fefw]\noutput=1080p\nrender_ratio=1\n");
    own_scene_install(0);   // not a supported base
    res_dynres_install();
    CHECK(!own::enabled() && own::start_problem() && !own::running());
    CHECK(own::installation_failed() && !res_rebuild_steps());
    CHECK(res_host_scaling());
    CHECK(res_preview(true).host);
    own::configure();
    own::set_view(own::View::Game);
    res_dynres_install();
    CHECK(own::running() && !res_host_scaling());
    own::cannot_start(true);
    CHECK(!own::running() && own::start_problem() && own::refused_for_good() && res_host_scaling());
    CHECK(res_preview(true).host && res_preview(true).render_w == 1912);
    own::cannot_start(false);
    CHECK(own::running());
    CHECK(!res_host_scaling());
    own::report_start_problem(own::StartProblem::Memory);
    CHECK(!own::refused_for_good() && !res_host_scaling() && !res_preview(true).host);   // it comes back
    own::report_start_problem(own::StartProblem::None);
    own_scene_check();   // no lifted depth function in this executable
    CHECK(!own::running() && res_host_scaling() && res_preview(true).host);
    config_set("gfx", "own_renderer", "0");
    own::configure();
}

// Our renderer is refused after the game has begun: the early depth pass goes back to what the game's configs say, and dynamic resolution, which ran with the
// game's rebuilds for ours, starts anew the way it works with the game's renderer. Waiting for memory changes nothing.
NXTEST(a_late_refusal_leaves_nothing_of_ours) {
    using namespace nvn::be::gpu;
    constexpr size_t kMainBytes = 0x2300000;
    const BuildTable table = g_build;
    const std::string id = game::main_build_id();
    game::set_main_build_id("DB93B0125F4850601D61C3EDDE012F8EB2ECFE77");
    REQUIRE(build_select(mem::kMainBase));
    const auto& at = g_build.res;
    REQUIRE(at.kConfigs + 96 < kMainBytes && at.kSettingsChanged < kMainBytes && at.kGraphicsGot + 8 < kMainBytes);
    auto* const main = static_cast<uint8_t*>(nxtest::host_alloc(kMainBytes));
    REQUIRE(main);
    alignas(8) static uint8_t configs[6][0x80] = {}, graphics[0x4000] = {};
    const auto put = [](void* to, const auto& v) { std::memcpy(to, &v, sizeof v); };
    const auto address = [](const void* p) { return reinterpret_cast<uint64_t>(p); };
    const uint64_t object = address(graphics), pointer = address(&object);
    put(main + at.kGraphicsGot, pointer);
    for (int i = 0; i < 6; ++i) {
        const int32_t sizes[4] = {1920, 1080, 960, 540};
        put(configs[i], sizes);
        configs[i][0x74] = i != 2 && i < 4;              // the early depth pass
        put(main + at.kConfigs + 16 * i, address(configs[i]));
    }
    const auto depth = [&] {
        std::string s;
        for (const auto& c : configs) s += c[0x74] ? '1' : '0';
        return s;
    };
    const auto width = [&] { int32_t w; std::memcpy(&w, configs[0] + 8, 4); return w; };

    config_load_string("[gfx]\nown_renderer=1\n[nvn]\ndynres=1\ndynres_host=1\n[fefw]\noutput=1080p\nrender_ratio=1\nultrawide=off\n");
    dynres_reset_for_test();
    own::configure();
    res_session_for_test(address(main), true);
    res_dynres_install();
    res_live_apply(false);                                 // as when the game asks for its scale
    res_frame();
    CHECK_EQ(depth(), "111111");
    CHECK(width() == 1920 && dynres_scale_percent() == 100 && !dynres_host_on());
    own::report_start_problem(own::StartProblem::Memory);
    res_frame();
    dynres_tick(1);
    CHECK(depth() == "111111" && width() == 1920 && dynres_scale_percent() == 100 && !dynres_host_on());

    own::cannot_start(true, own::StartProblem::Feature);
    main[at.kSettingsChanged] = 0;
    res_frame();
    CHECK_EQ(depth(), "110100");
    CHECK_EQ(dynres_scale_percent(), 0);
    res_frame();                                           // the render size is cut a little under the output first
    CHECK(width() == 1912 && main[at.kSettingsChanged] == 1 && dynres_scale_percent() == 0);
    const int32_t cut[2] = {1912, 1072};
    put(graphics + 0x33f8, cut);                           // the game has built its targets anew
    res_frame();
    CHECK(dynres_scale_percent() == 100 && !dynres_host_on());
    dynres_tick(2);
    CHECK(dynres_host_on() && gfx::tuning().dynres_host_one_mode.load() && gfx::tuning().dynres_host_scale.load() == 1.0f);
    for (int i = 0; i < 3; ++i) res_frame();               // once
    CHECK(depth() == "110100" && width() == 1912 && dynres_scale_percent() == 100);

    res_session_for_test(0, false);
    dynres_reset_for_test();
    gfx::tuning().dynres_host_comp.store(1.0f);
    config_load_string("");
    own::configure();
    modnotice::reset_for_tests();
    game::set_main_build_id(id);
    g_build = table;
    nxtest::host_free(main, kMainBytes);
}

NXTEST(menu_edits_apply_together_on_the_next_frame) {
    ResolutionChanges changes;
    CHECK(changes.take_edit() == ResolutionChanges::None && changes.take_toggle() == -1);
    changes.request(true);
    changes.toggle(true);
    changes.request(false);
    changes.toggle(false);
    CHECK(changes.take_edit() == ResolutionChanges::Force);
    CHECK(changes.take_toggle() == 0);
    CHECK(changes.take_edit() == ResolutionChanges::None && changes.take_toggle() == -1);
    changes.request(false);
    changes.toggle(true);
    CHECK(changes.take_edit() == ResolutionChanges::Size && changes.take_toggle() == 1);
}

NXTEST(rebuild_requests_wait_for_the_main_thread) {
    DynamicScale scale;
    CHECK(!scale.begin_frame());
    scale.request(0.9f);
    CHECK(scale.current() == 1.0f);
    CHECK(scale.begin_frame() && scale.current() == 0.9f);
    CHECK(!scale.begin_frame());
    scale.request(0.8f);
    scale.request(1.0f);   // paused or switched off before the next frame
    CHECK(scale.current() == 0.9f);
    CHECK(scale.begin_frame() && scale.current() == 1.0f);
    CHECK(!scale.begin_frame());
}

NXTEST(native_returns_to_dlaa) {
    using extras::return_to_dlaa;
    constexpr VkExtent2D full{1920, 1080}, down{1728, 972};
    // A scaling mode can still accept a full-size input. Ask for DLAA again on the return step only.
    CHECK(!return_to_dlaa(1, true, true, false, 0, full, full));
    CHECK(!return_to_dlaa(1, false, true, false, 0, down, full));
    CHECK(return_to_dlaa(1, true, false, false, 0, full, full));
    CHECK(!return_to_dlaa(1, true, false, false, 0, {1920, 972}, full));
    CHECK(!return_to_dlaa(0, true, false, false, 0, full, full));
    CHECK(!return_to_dlaa(0, true, false, true, 1, full, full));
    CHECK(return_to_dlaa(0, false, false, false, 1, {1912, 1072}, full));
}

NXTEST(chinese_live_state) {
    const auto game = std::filesystem::path(__FILE__).parent_path().parent_path();
    std::ifstream zh(game / "../../../locales/zh.ini");
    REQUIRE(zh.good());
    std::unordered_set<std::string> keys;
    for (std::string line; std::getline(zh, line);) {
        const auto eq = line.find_first_of("=\t");
        if (eq != std::string::npos && line.find_first_not_of(" \t", eq + 1) != std::string::npos)
            keys.insert(line.substr(0, line.find_last_not_of(" \t", eq - 1) + 1));
    }
    const auto check = [&](const std::string& key) {
        if (key.empty() || keys.contains(key)) return;
        std::printf("Missing Chinese translation for %s\n", key.c_str());
        CHECK(false);
    };
    for (const char* key : {"Clear##render", "Render %d x %d -> %d x %d (%d%%)",
                            "Using Game. This game version or build has no {renderer} support.",
                            "Using Game. The {renderer} hook record has the wrong size. Run Set up again.",
                            "Using Game. {renderer} could not start. Check the log for details.",
                            "Using Game. {renderer} ran out of memory and will retry.",
                            "Using Game. This graphics card lacks a feature that {renderer} needs. The log names it.",
                            "Using Game. The graphics driver refused a {renderer} shader. Update the driver. The log names it.",
                            "{renderer} could not draw this scene. The driver refused a shader pipeline.",
                            "{renderer} ran out of memory for this scene and will retry. Game is shown until then.",
                            "{renderer} could not put its picture on the screen. Game is shown. The log names the cause.",
                            "Fixed render size: %d x %d. Console output is 16:9.", "on", "asked for, not running (see the log)",
                            "paused: vsync is on and the display is under twice the game's frame rate",
                            "Running: %s, %s. Frame generation %s.", "Game renderer", "{renderer} renderer", "Split ({renderer} half)", "No scene",
                            "no new upscaling", "no upscaler", "Live render state", "Scene: %s", "No upscaler ran on this scene.",
                            "%s could not run on the {renderer} scene.", "With {renderer} each step rebuilds the render targets, which can cause a short pause.",
                            "Each step rebuilds the render targets, which can cause a short pause.", "Dynamic resolution is running. Requested scale",
                            "These aspect ratios differ by over 2%. Game will draw this scene instead of {renderer}.",
                            "Choose Clear beside Fixed render size ([fefw] render) to use Render scale.",
                            "Remove NXRT_FEFW_RENDER and restart to use Render scale.", "(render-target pool limit)", ", ultrawide",
                            "Adjust over gameplay", "Up / down select    Left / right adjust", "Set by configuration", "Applies on restart",
                            "Needs active HDR output", "Original", "Use the game's Brightness menu",
                            "Shared with the game's Brightness menu", "Needs Highlights to peak",
                            "Active: SDR", "Active: HDR10", "Active: Native HDR10", "Active: scRGB", "Active: Native scRGB",
                            "Same HDR picture, different encoding", "Left deepens dark tones. Right lifts them.",
                            "HDR10 and scRGB carry the same picture. Auto prefers HDR10 when available.",
                            "Off limits highlights to paper white", "1 keeps the original highlights. 2 brightens them.",
                            "Paper white %.0f nits, peak %.0f nits", "Waiting for the game's HDR10 picture",
                            "On requests the game's HDR picture. Auto uses it when the operating system has HDR enabled for this display.",
                            "2.2 (TV) darkens near-black tones", "Auto follows the display's HDR setting", "No HDR signal available",
                            "FSR 1 and NIS only apply when enlarging the output",
                            "Colour Blind Filter is off", "Colour Blind Filter", "Filter Strength", "Protanopia", "Deuteranopia", "Tritanopia"})
        check(key);
    for (int i = 0; i < static_cast<int>(own::Shown::Count); ++i)
        check(nvn::be::gpu::scene_status(static_cast<own::Shown>(i), own::View::Own, nullptr, true).why);
    check(nvn::be::gpu::scene_status(own::Shown::Nothing, own::View::Game, nullptr, true).why);
    check(nvn::be::gpu::scene_status(own::Shown::Ours, own::View::Own, nullptr, true, true).why);
    for (int i = 0; i <= static_cast<int>(render_status::Backend::Xess); ++i)
        check(render_status::backend_name(static_cast<render_status::Backend>(i)));
    for (int i = 0; i <= static_cast<int>(render_status::FrameGen::Missing); ++i)
        check(render_status::framegen_name(static_cast<render_status::FrameGen>(i)));
    for (int i = 0; i <= static_cast<int>(render_status::Pause::Unfocused); ++i)
        check(render_status::pause_name(static_cast<render_status::Pause>(i)));
    std::ifstream menu(game / "ObeliskChamber_menu.cpp");
    REQUIRE(menu.good());
    bool live = false;
    for (std::string line; std::getline(menu, line);) {
        if (line.starts_with("const char* live_tier_name(")) live = true;
        if (line.starts_with("void graphics_page(")) break;
        if (!live) continue;
        for (const char* prefix : {"tr(\"", "return \""}) {
            for (auto i = line.find(prefix); i != std::string::npos; i = line.find(prefix, i)) {
                // Match tr() as a whole name, including in lines that also call config_get_str().
                if (i && (line[i - 1] == '_' || std::isalnum(static_cast<unsigned char>(line[i - 1])))) {
                    ++i;
                    continue;
                }
                i = line.find('"', i) + 1;
                check(line.substr(i, line.find('"', i) - i));
            }
        }
    }
    CHECK(live);
}
