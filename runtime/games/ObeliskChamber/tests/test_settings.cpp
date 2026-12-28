// SPDX-License-Identifier: GPL-3.0-or-later
// Settings shared by the F1 overlay and Recomp Options, with temporary files and no window.
#include <windows.h>

#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <fstream>
#include <string>

#include "ObeliskChamber_game.h"
#include "ObeliskChamber_presets.h"
#include "imgui.h"
#include "imgui_internal.h"
#include "nxrt/config.h"
#include "nxrt/extras.h"
#include "nxrt/hooks.h"
#include "nxrt/log.h"
#include "nxrt/mod_notice.h"
#include "nxrt/play.h"
#include "play/play_game.h"
#include "play/play_ui.h"
#include "test_framework.h"

NXTEST_GROUP(fefw_settings)

namespace nxrt::games::ObeliskChamber {
void draw_upscaler_for_tests();
void draw_footer_for_tests(const char* help, const char* notice);
std::string option_for_tests(const char* label, int step = 0, const char** help = nullptr);
void reset_options_for_tests();
}

namespace {
using namespace nxrt;
using namespace nxrt::games::ObeliskChamber;
namespace stdfs = std::filesystem;

struct Files {
    stdfs::path dir = stdfs::temp_directory_path() / ("nxrt_settings_" + std::to_string(GetCurrentProcessId()));
    stdfs::path ini = dir / "game.ini";
    Files(const char* text) {
        stdfs::create_directories(dir);
        std::ofstream(ini) << text;
        CHECK(config_load_file(ini.string().c_str()));
    }
    ~Files() {
        config_clear();
        std::error_code ec;
        stdfs::remove_all(dir, ec);
    }
};

struct Override {
    const char* key;
    std::string previous;
    Override(const char* name, const char* value) : key(name), previous(std::getenv(name) ? std::getenv(name) : "") {
        _putenv_s(key, value);
    }
    ~Override() { _putenv_s(key, previous.c_str()); }
};

NXTEST(drawing_the_dlss_row_keeps_the_inherited_model) {
    Files files("[dlss]\nupscaler = auto\n");
    extras::Settings s;
    s.upscale.dlss_preset = extras::dlss_preset_from_word("m");
    extras::set_settings(s);
    extras::set_dlss_preset_override(-1);
    ImGui::CreateContext();
    auto& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = ImVec2(1280, 720);
    unsigned char* pixels;
    int w, h;
    io.Fonts->GetTexDataAsRGBA32(&pixels, &w, &h);
    const char* var = "NXRT_DLSS_UPSCALER";
    const auto draw = [&](bool locked) {
        ImGui::NewFrame();
        ImGui::SetNextWindowSize(io.DisplaySize);
        ImGui::Begin("Graphics");
        ImGui::LogToBuffer();
        draw_upscaler_for_tests();
        const std::string log = GImGui->LogBuffer.c_str();
        CHECK((log.find(var) != std::string::npos) == locked);
        CHECK_EQ(log.find(var), log.rfind(var));
        CHECK(log.find("controls.ini") != std::string::npos);
        ImGui::LogFinish();
        ImGui::End();
        ImGui::Render();
        CHECK_EQ(extras::dlss_preset(), s.upscale.dlss_preset);
        CHECK(!config_has("dlss", "preset"));
    };
    for (const char* mode : {"auto", "dlss"}) {
        config_set("dlss", "upscaler", mode);
        Override unlocked(var, "");
        draw(false);
        Override locked(var, mode);
        draw(true);
    }
    ImGui::DestroyContext();
    CHECK_EQ(option_for_tests("DLSS Model"), "M");
    stdfs::create_directory(files.ini.string() + ".tmp");
    CHECK_EQ(option_for_tests("DLSS Model", 1), "M");
    CHECK_EQ(extras::dlss_preset(), s.upscale.dlss_preset);
    stdfs::remove(files.ini.string() + ".tmp");
    CHECK_EQ(option_for_tests("DLSS Model", 1), "E");
    CHECK_EQ(config_get_str("dlss", "preset"), "e");
    CHECK_EQ(extras::dlss_preset(), extras::dlss_preset_from_word("e"));
    extras::set_dlss_preset_override(-1);
}

NXTEST(long_menu_text_stays_clear_of_the_footer_buttons) {
    ImGui::CreateContext();
    auto& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = ImVec2(1280, 720);
    unsigned char* pixels;
    int w, h;
    io.Fonts->GetTexDataAsRGBA32(&pixels, &w, &h);
    for (float width : {720.f, 1180.f}) {
        ImGui::NewFrame();
        ImGui::SetNextWindowPos(ImVec2(0, 0));
        ImGui::SetNextWindowSize(ImVec2(width, 480));
        ImGui::Begin("Footer");
        ImGui::SetCursorPosY(400);
        const std::string text(1024, 'W');
        draw_footer_for_tests(text.c_str(), text.c_str());
        const float y = ImGui::GetItemRectMin().y;
        const float x = ImGui::GetItemRectMin().x - ImGui::GetStyle().ItemSpacing.x -
                        ImGui::CalcTextSize("Click again to quit").x - ImGui::GetStyle().FramePadding.x * 6;
        bool help = false, notice = false;
        for (const auto& cmd : ImGui::GetWindowDrawList()->CmdBuffer) {
            if (cmd.ElemCount == 0) continue;
            const auto& clip = cmd.ClipRect;
            if (clip.y >= 400 && clip.w <= y) help = true;
            if (clip.y >= y && clip.z <= x) notice = true;
        }
        CHECK(help);
        CHECK(notice);
        ImGui::End();
        ImGui::Render();
    }
    ImGui::DestroyContext();
}

NXTEST(reset_clears_the_testing_rate) {
    Files files("[fefw]\nfps240 = 1\n");
    CHECK(option_for_tests("Gameplay Frame Rate").find("240") != std::string::npos);
    reset_options_for_tests();
    CHECK(!config_get_bool("fefw", "fps240", true));
    CHECK_EQ(option_for_tests("Gameplay Frame Rate"), "30 fps");
}

NXTEST(reset_preserves_hidden_upscaler_settings) {
    Files files("[dlss]\nupscaler = dlss\nhistory_weight = 24\nsharpness = 0.5\n");
    reset_options_for_tests();
    CHECK_EQ(config_get_str("dlss", "upscaler"), "taau");
    CHECK_EQ(config_get_double("dlss", "history_weight"), 24.0);
    CHECK_EQ(config_get_double("dlss", "sharpness"), 0.5);
}

NXTEST(preset_stops_at_the_first_failed_field) {
    for (int fail = 0; fail <= 7; ++fail) {
        int writes = 0;
        const int saved = save_graphics_preset(kGraphicsPresets[0], [&](int i, const char*) { ++writes; return i != fail; });
        CHECK_EQ(saved, fail);
        CHECK_EQ(writes, fail == 7 ? 7 : fail + 1);
    }
}

NXTEST(preset_reports_restart_fields_and_failed_saves) {
    Files files("[fefw]\nquality = console\n");
    // A directory in place of the temporary file makes the rename impossible.
    stdfs::create_directory(files.ini.string() + ".tmp");
    const char* help = "";
    const auto result = option_for_tests("Graphics Preset", 1, &help);
    CHECK(std::string(help).find("restart") != std::string::npos);
    CHECK_EQ(result, "Not saved");
    CHECK_EQ(config_get_str("fefw", "quality"), "console");
    stdfs::remove(files.ini.string() + ".tmp");
    CHECK_EQ(option_for_tests("Graphics Preset", 1), "High");
    CHECK_EQ(config_get_str("fefw", "quality"), "docked");
}

NXTEST(reset_restores_render_scale_and_dynamic_resolution) {
    Files files("[fefw]\nrender = 1024x768\nrender_ratio = 1.0\n[nvn]\ndynres = 1\ndynres_target = 90\ndynres_min = 0.5\ndynres_gain = 1\n");
    {
        Override fixed("NXRT_FEFW_RENDER", "1280x720"), dynamic("NXRT_NVN_DYNRES", "0");
        reset_options_for_tests();
        CHECK_EQ(config_get_str("fefw", "render"), "1280x720");
        CHECK(!config_get_bool("nvn", "dynres", true));
    }
    REQUIRE(config_load_file(files.ini.string().c_str()));
    CHECK(config_get_str("fefw", "render").empty());
    CHECK(config_get_str("fefw", "render_ratio") != "1.0");
    CHECK(!config_get_bool("nvn", "dynres", true));
    CHECK_EQ(config_get_int("nvn", "dynres_target"), 0);
    CHECK_EQ(config_get_double("nvn", "dynres_min"), 0.7);
    CHECK_EQ(config_get_int("nvn", "dynres_gain"), 3);
}

NXTEST(environment_blocks_edits_but_reset_saves_defaults_for_next_start) {
    Files files("[gfx]\nown_renderer = 1\nown_glow_width = picture\n"
                "[fefw]\nquality = console\nfps240 = 1\noutput = console\ncamera_speed_mouse = 2\n"
                "[dlss]\nupscaler = dlss\npreset = j\nframe_gen = dlss\n");
    {
        Override renderer("NXRT_GFX_OWN_RENDERER", "0"), glow("NXRT_GFX_OWN_GLOW_WIDTH", "console");
        Override quality("NXRT_FEFW_QUALITY", "console"), rate("NXRT_FEFW_FPS240", "0"), model("NXRT_DLSS_PRESET", "m");
        Override output("NXRT_FEFW_OUTPUT", "screen"), speed("NXRT_FEFW_CAMERA_SPEED_MOUSE", "1"), fg("NXRT_DLSS_FRAME_GEN", "0");
        extras::set_dlss_preset_override(extras::dlss_preset_from_word("m"));
        const auto contents = [&] {
            std::ifstream in(files.ini);
            return std::string(std::istreambuf_iterator<char>(in), {});
        };
        const auto before = contents();
        CHECK_EQ(option_for_tests("Graphics Preset", 1), "Not saved (environment)");
        CHECK_EQ(option_for_tests("Gameplay Frame Rate", 1), "30 fps (env)");
        CHECK_EQ(option_for_tests("DLSS Model", 1), "M (env)");
        CHECK_EQ(contents(), before);
        reset_options_for_tests();
        CHECK_EQ(extras::dlss_preset(), extras::dlss_preset_from_word("m"));
    }
    extras::set_dlss_preset_override(-1);
    REQUIRE(config_load_file(files.ini.string().c_str()));
    CHECK_EQ(config_get_str("gfx", "own_renderer"), "0");
    CHECK_EQ(config_get_str("gfx", "own_glow_width"), "console");
    CHECK_EQ(config_get_str("dlss", "preset"), "default");
    CHECK_EQ(config_get_str("dlss", "frame_gen"), "0");
    CHECK_EQ(config_get_str("fefw", "output"), "screen");
    CHECK_EQ(config_get_str("fefw", "camera_speed_mouse"), "1");
    CHECK_EQ(config_get_str("fefw", "fps240"), "0");
}

NXTEST(presets_write_all_seven_fields_in_both_directions) {
    Files files("[fefw]\nquality = console\n");
    CHECK_EQ(option_for_tests("Graphics Preset"), "Medium");
    for (int index : {1, 0, 1, 2, 3, 4}) {
        const auto& p = kGraphicsPresets[index];
        const int dir = graphics_preset_current() > index ? -1 : 1;
        CHECK_EQ(option_for_tests("Graphics Preset", dir), p.name);
        REQUIRE(config_load_file(files.ini.string().c_str()));
        for (int k = 0; k < 7; ++k) CHECK_EQ(config_get_str("fefw", kPresetKeys[k]), preset_value(p, k));
    }
}

NXTEST(single_edits_recover_the_preset_after_a_partial_save) {
    Files files("[fefw]\nquality = console\n");
    // Let the first two writes reach the file, then block the temporary file for the third.
    const auto level = log_level();
    log_set_level(LogLevel::Info);
    log_set_sink([](LogLevel, const char* line, void* user) {
        if (std::strstr(line, "[fefw] shadow_size = 2048 written")) {
            std::error_code ec;
            stdfs::create_directory(static_cast<Files*>(user)->ini.string() + ".tmp", ec);
        }
    }, &files);
    const auto result = option_for_tests("Graphics Preset", 1);
    log_set_sink(nullptr, nullptr);
    log_set_level(level);
    CHECK_EQ(result, "Partly saved");
    REQUIRE(config_load_file(files.ini.string().c_str()));
    CHECK_EQ(config_get_str("fefw", "render_ratio"), "0.67");
    CHECK_EQ(config_get_str("fefw", "shadow_size"), "2048");
    CHECK_EQ(config_get_str("fefw", "quality"), "console");
    stdfs::remove(files.ini.string() + ".tmp");
    option_for_tests("Quality", 1);
    CHECK_EQ(option_for_tests("Graphics Preset"), "High");
    for (const char* label : {"Reflections", "Ambient Occlusion", "Crowd Detail", "Scenery Detail"}) {
        option_for_tests(label, 1);
        stdfs::create_directory(files.ini.string() + ".tmp");
        CHECK_EQ(option_for_tests("Graphics Preset", 1), "Not saved");
        stdfs::remove(files.ini.string() + ".tmp");
        option_for_tests(label, -1);
        CHECK_EQ(option_for_tests("Graphics Preset"), "High");
    }
}

NXTEST(restore_defaults_warns_once_for_multiple_failed_writes) {
    Files files("[fefw]\noutput = console\nfps120 = 1\nquality = docked\nshadow_size = 4096\ncamera_speed_pad = 2\n[dlss]\nframe_gen = dlss\n");
    stdfs::create_directory(files.ini.string() + ".tmp");
    modnotice::reset_for_tests();
    reset_options_for_tests();
    CHECK_EQ(modnotice::stats_for_tests().posted, 1u);
    CHECK_EQ(modnotice::stats_for_tests().coalesced, 0u);
    CHECK_EQ(config_get_str("fefw", "quality"), "docked");
    CHECK_EQ(config_get_str("fefw", "fps120"), "1");
    modnotice::reset_for_tests();
}
}  // namespace
