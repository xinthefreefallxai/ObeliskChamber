// SPDX-License-Identifier: GPL-3.0-or-later
// The gameplay rate is changed while the game runs, and nothing else: the frame limit follows it at the next frame, up and down again, and the
// player's own limit stays as it was saved. Play mode as it runs in the game, without a window.
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include "ObeliskChamber_game.h"
#include "nvn_gpu_internal.h"
#include "nxrt/config.h"
#include "nxrt/frame_limiter.h"
#include "nxrt/game.h"
#include "nxrt/hooks.h"
#include "nxrt/platform.h"
#include "nxrt/play.h"
#include "play/play_game.h"
#include "play/play_ui.h"
#include "test_framework.h"
#include "test_platform.h"

NXTEST_GROUP(fefw_frame_cap)

namespace nxrt::games::ObeliskChamber {
std::string option_for_tests(const char* label, int step = 0, const char** help = nullptr);
}

namespace {
using namespace nxrt;
namespace stdfs = std::filesystem;
constexpr uint64_t kBase = 0x5B00000000ull;
constexpr double kHz = 100;                 // the display's

void frame() {
    ::Ctx c{};
    nx_hook_entry(&c, kBase + game::info().play->frame_update);
}
double cap_now() { return play::limiter()->target_fps(); }

std::string text_of(const stdfs::path& p) {
    std::ifstream in(p);
    return std::string(std::istreambuf_iterator<char>(in), {});
}
}  // namespace

NXTEST(dynamic_resolution_respects_the_actual_pace) {
    using nvn::be::gpu::dynres_hold_scale;
    using nvn::be::gpu::dynres_paced_target;
    const double saved_floor = frame_cap_floor();
    set_frame_cap_floor(120);
    FrameLimiter lim;
    CHECK(!dynres_hold_scale(120, nullptr));
    CHECK_EQ(dynres_paced_target(144, nullptr), 144);
    CHECK_EQ(dynres_paced_target(144, &lim), 144);
    lim.set_game_fps(120);
    CHECK_EQ(dynres_paced_target(144, &lim), 120);
    CHECK_EQ(dynres_paced_target(90, &lim), 90);
    lim.set_target_fps(59.94);
    CHECK_EQ(dynres_paced_target(120, &lim), 59.94);
    CHECK(!dynres_hold_scale(120, &lim));
    lim.set_game_fps(114);
    CHECK(!dynres_hold_scale(120, &lim));
    lim.set_game_fps(60);
    CHECK(dynres_hold_scale(120, &lim));
    set_frame_cap_floor(60);
    CHECK(!dynres_hold_scale(120, &lim));
    lim.set_game_fps(30);
    CHECK(dynres_hold_scale(60, &lim));
    CHECK(!dynres_hold_scale(0, &lim));
    CHECK_EQ(dynres_paced_target(120, &lim), 30);
    CHECK_EQ(dynres_paced_target(0, &lim), 0);
    lim.set_target_fps(0);
    lim.set_game_fps(240);
    CHECK_EQ(dynres_paced_target(144, &lim), 144);
    set_frame_cap_floor(saved_floor);
}

NXTEST(the_frame_limit_follows_the_gameplay_rate) {
    for (const char* set : {"NXRT_FEFW_FPS60", "NXRT_FEFW_FPS120", "NXRT_FEFW_FPS240", "NXRT_LATENCY_VSYNC_CAP", "NXRT_NVN_DYNRES_TARGET"})
        nxtest::set_env(set, "");   // the file below counts
    const auto dir = stdfs::temp_directory_path() / ("nxrt_frame_cap_" + std::to_string(nxtest::process_id()));
    stdfs::create_directories(dir);
    const auto controls = dir / "controls.ini", ini = dir / "game.ini";
    std::ofstream(ini) << "[play]\ncontrols = " << controls.string() << "\ngame_base = 0x5B00000000\n[fefw]\nfps60 = 0\nfps120 = 0\n[nvn]\ndynres_target = 144\n";
    REQUIRE(config_load_file(ini.string().c_str()));
    nxtest::set_env("NXRT_FORCE_REFRESH_HZ", "100");
    REQUIRE(platform::init());
    play::load();
    play::StartOptions o;
    o.overlay = false;
    REQUIRE(play::start(o));

    const double vsync = kHz * 0.9995;
    struct Row { bool vsync; int limit; double at30, at60, at120; };
    const Row rows[] = {
        {false, 60, 60, 60, 120},    {false, 30, 30, 60, 120}, {false, 240, 240, 240, 240}, {false, 0, 0, 0, 0},
        {false, -1, kHz, kHz, kHz},  {true, 60, 60, 60, vsync}, {true, 30, 30, 60, vsync},  {true, -1, vsync, vsync, vsync}, {true, 0, 0, 0, 0},
    };
    for (const Row& row : rows) {
        auto s = play::ui_host()->settings();
        s.display.vsync = row.vsync;
        s.display.fps_cap = row.limit;
        play::ui_host()->apply(s);
        frame();
        if (!stdfs::exists(controls)) return nxtest::skip("play mode was started by another group in this process, with its own settings");
        const auto now = [&](double want) {
            frame();
            CHECK_MSG(cap_now() == want, (std::string(row.vsync ? "vsync, " : "") + "limit " + std::to_string(row.limit) + ": " + std::to_string(cap_now()) +
                                          " instead of " + std::to_string(want)).c_str());
        };
        now(row.at30);
        const std::string saved = text_of(controls);
        // As the F1 menu does it.
        for (const int rate : {120, 30, 60, 120, 60, 30}) {
            games::ObeliskChamber::play_set_rate(rate);
            now(rate == 120 ? row.at120 : rate == 60 ? row.at60 : row.at30);
        }
        // The in-game options: 30, 60, 120 and back.
        using games::ObeliskChamber::option_for_tests;
        const char* const kRow = "Gameplay Frame Rate";
        CHECK_EQ(option_for_tests("Dynamic Target"), "30 fps");
        CHECK_EQ(option_for_tests(kRow, 1), "60 fps");
        CHECK_EQ(option_for_tests("Dynamic Target"), "60 fps");
        now(row.at60);
        CHECK_EQ(option_for_tests(kRow, 1), "120 fps");
        CHECK_EQ(option_for_tests("Dynamic Target"), "120 fps");
        now(row.at120);
        CHECK_EQ(option_for_tests(kRow, -1), "60 fps");
        now(row.at60);
        CHECK_EQ(option_for_tests(kRow, -1), "30 fps");
        now(row.at30);
        CHECK_EQ(config_get_int("nvn", "dynres_target"), 144);
        if (row.limit == 240) CHECK_EQ(option_for_tests("Frame Limit"), "240 fps");
        CHECK_EQ(play::ui_host()->settings().display.fps_cap, row.limit);
        CHECK(!saved.empty() && text_of(controls) == saved);
    }
    using games::ObeliskChamber::option_for_tests;
    CHECK_EQ(option_for_tests("Dynamic Target", 1), "Paused");
    for (const char* rate : {"30 fps", "60 fps", "120 fps"}) {
        CHECK_EQ(option_for_tests("Gameplay Frame Rate"), rate);
        CHECK_EQ(option_for_tests("Dynamic Target", -1), rate);
        CHECK_EQ(option_for_tests("Dynamic Target", 1), "Paused");
        option_for_tests("Gameplay Frame Rate", 1);
    }
    play::stop();
    config_clear();
    std::error_code ec;
    stdfs::remove_all(dir, ec);
}
