// SPDX-License-Identifier: GPL-3.0-or-later
// Settings shared by the F1 overlay and Recomp Options, with temporary files and no window.

#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iterator>
#include <fstream>
#include <string>

#include "ObeliskChamber_build.h"
#include "ObeliskChamber_game.h"
#include "ObeliskChamber_presets.h"
#include "imgui.h"
#include "imgui_internal.h"
#include "nxrt/abi.h"
#include "nxrt/config.h"
#include "nxrt/dispatch.h"
#include "nxrt/extras.h"
#include "nxrt/hooks.h"
#include "nxrt/log.h"
#include "nxrt/memory.h"
#include "nxrt/mod_notice.h"
#include "nxrt/play.h"
#include "play/play_game.h"
#include "play/play_ui.h"
#include "test_platform.h"

NXTEST_GROUP(fefw_settings)

namespace nxrt::play {
void apply_live_extras(extras::Settings s);
}

namespace nxrt::games::ObeliskChamber {
std::string pending_hdr_for_tests(const extras::HdrSettings& boot, const extras::HdrSettings& edit, bool draw = false);
void draw_upscaler_for_tests();
bool draw_picture_for_tests(PicturePage page, int& row);
void brightness_frame_for_tests(::Ctx* c, uint64_t base);
void draw_footer_for_tests(const char* help, const char* notice);
std::string option_for_tests(const char* label, int step = 0, const char** help = nullptr);
void reset_options_for_tests();
}

namespace {
using namespace nxrt;
using namespace nxrt::games::ObeliskChamber;
namespace stdfs = std::filesystem;

struct Files {
    stdfs::path dir = stdfs::temp_directory_path() / ("nxrt_settings_" + std::to_string(nxtest::process_id()));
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
        nxtest::set_env(key, value);
    }
    ~Override() { nxtest::set_env(key, previous.c_str()); }
};

NXTEST(hdr_ini_accepts_old_native_settings_as_on) {
    Files files("[hdr]\nmode = native\n");
    CHECK(extras::settings_from_config().hdr.mode == extras::HdrMode::On);
    Override mode("NXRT_HDR_MODE", "game");
    CHECK(extras::settings_from_config().hdr.mode == extras::HdrMode::On);
}

NXTEST(hdr_edits_switch_output_live_without_a_restart) {
    Files files("");
    const auto before = extras::settings();
    for (auto mode : {extras::HdrMode::On, extras::HdrMode::Auto}) {
        play::Settings edit;
        auto& h = edit.extras.hdr;
        h.mode = extras::HdrMode::Off;
        const auto boot = h;
        extras::set_settings(edit.extras);
        h.native_highlights = false;
        h.mode = mode;
        CHECK(pending_hdr_for_tests(boot, h).empty());
        h.format = extras::HdrFormat::ScRgb;
        h.peak_nits = 1200;
        h.paper_white_nits = 180;
        h.highlight_boost = 0.5;
        h.ui_nits = 140;
        play::apply_live_extras(edit.extras);
        const auto live = extras::settings().hdr;
        CHECK(!live.native_highlights && live.mode == h.mode && live.format == h.format);
        CHECK(live.peak_nits == 1200 && live.paper_white_nits == 180 && live.highlight_boost == 0.5 && live.ui_nits == 140);
        const auto path = (files.dir / "controls.ini").string();
        std::string err;
        play::Settings saved;
        REQUIRE(play::save_settings(path, edit, &err));
        REQUIRE(play::load_settings(path, &saved, &err));
        CHECK(!saved.extras.hdr.native_highlights && saved.extras.hdr.mode == mode);
        CHECK(pending_hdr_for_tests(saved.extras.hdr, saved.extras.hdr).empty());
    }
    extras::set_settings(before);
}

NXTEST(hdr_switch_uses_the_game_window_and_drains_pq_frames) {
    Files files("");
    const auto before = extras::settings();
    const auto state = extras::hdr_state();
    auto s = before;
    s.hdr.mode = extras::HdrMode::Off;
    extras::set_settings(s);
    extras::HdrState hs;
    extras::hdr_set_state(hs);
    extras::hdr_note_native_frame(true);  // ten-bit startup window while SDR is active
    CHECK(!extras::hdr_state().native_frame);
    s.hdr.mode = extras::HdrMode::On;
    s.hdr.peak_nits = 800;
    s.hdr.paper_white_nits = 180;
    play::apply_live_extras(s);
    CHECK(extras::hdr_mode_native());
    CHECK(!extras::hdr_game_pq());  // wait for the HDR10 swapchain
    hs.output = extras::OutputKind::Hdr10;
    hs.game_pq = true;
    extras::hdr_set_output(hs);
    CHECK(extras::hdr_game_pq() && !extras::hdr_state().native_frame);
    extras::hdr_note_native_frame(true);
    for (auto mode : {extras::HdrMode::On, extras::HdrMode::Auto}) {
        const auto serial = extras::hdr_state().metadata_serial;
        s.hdr.mode = mode;
        s.hdr.peak_nits = mode == extras::HdrMode::On ? 1000 : 1200;
        s.hdr.paper_white_nits = mode == extras::HdrMode::On ? 200 : 240;
        play::apply_live_extras(s);
        const auto active = extras::hdr_state();
        CHECK(active.game_pq && active.native_frame && active.output == extras::OutputKind::Hdr10);
        CHECK_EQ(active.peak_nits, s.hdr.peak_nits);
        CHECK_EQ(active.paper_white_nits, s.hdr.paper_white_nits);
        CHECK(active.metadata_serial != serial);
    }
    s.hdr.mode = extras::HdrMode::Off;
    play::apply_live_extras(s);
    CHECK(!extras::hdr_mode_native() && extras::hdr_state().native_frame);  // still draining PQ frames
    extras::hdr_note_native_frame(false);
    CHECK(!extras::hdr_state().native_frame);
    s.hdr.mode = extras::HdrMode::Auto;
    play::apply_live_extras(s);
    CHECK(extras::hdr_mode_native());
    CHECK(pending_hdr_for_tests(before.hdr, s.hdr).empty());
    extras::set_settings(before);
    extras::hdr_set_state(state);
}

NXTEST(fixed_hdr_rows_show_the_running_value_and_source_without_promising_a_restart) {
    Files files("[hdr]\nmode = on\nformat = scrgb\n");
    Override highlights("NXRT_HDR_NATIVE_HIGHLIGHTS", "1");
    extras::HdrSettings boot, edit;
    boot.mode = extras::HdrMode::On;
    boot.format = extras::HdrFormat::ScRgb;
    boot.native_highlights = true;
    edit.mode = extras::HdrMode::Off;
    edit.format = extras::HdrFormat::Auto;
    edit.native_highlights = false;
    ImGui::CreateContext();
    auto& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = ImVec2(1280, 720);
    unsigned char* pixels;
    int w, h;
    io.Fonts->GetTexDataAsRGBA32(&pixels, &w, &h);
    ImGui::NewFrame();
    ImGui::SetNextWindowSize(io.DisplaySize);
    ImGui::Begin("Graphics");
    ImGui::LogToBuffer();
    CHECK(pending_hdr_for_tests(boot, edit, true).empty());
    const std::string log = GImGui->LogBuffer.c_str();
    CHECK(log.find("On (set by ObeliskChamber.ini [hdr] mode)") != std::string::npos);
    CHECK(log.find("scRGB (set by ObeliskChamber.ini [hdr] format)") != std::string::npos);
    CHECK(log.find("On (set by NXRT_HDR_NATIVE_HIGHLIGHTS)") != std::string::npos);
    CHECK(log.find("restart") == std::string::npos);
    ImGui::LogFinish();
    ImGui::End();
    ImGui::Render();
    ImGui::DestroyContext();
    config_clear();
    CHECK(pending_hdr_for_tests(boot, edit).empty());
}

NXTEST(picture_strip_only_draws_at_the_bottom_and_uses_the_shared_settings) {
    Files files("[hdr]\nmode = on\n");
    CHECK_EQ(option_for_tests("HDR Settings"), "HDR output");
    CHECK_EQ(option_for_tests("HDR Settings", 1), "Signal");
    CHECK_EQ(option_for_tests("HDR Settings", -1), "HDR output");
    CHECK_EQ(option_for_tests("Picture Filters", 1), "Contrast");
    CHECK_EQ(option_for_tests("Picture Filters", -1), "Preset");
    CHECK_EQ(option_for_tests("Picture Filters", -1), "Filter Strength");
    CHECK_EQ(option_for_tests("Picture Filters", 1), "Preset");
    const auto original = play::ui_host()->settings();
    play::Settings edit;
    edit.extras.hdr.mode = extras::HdrMode::On;
    play::ui_host()->apply(edit);
    ImGui::CreateContext();
    auto& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
    io.IniFilename = nullptr;
    io.DisplaySize = ImVec2(1280, 720);
    unsigned char* pixels;
    int w, h;
    io.Fonts->GetTexDataAsRGBA32(&pixels, &w, &h);
    int row = -1;
    PicturePage page = PicturePage::Hdr;
    const auto draw = [&] {
        ImGui::NewFrame();
        const bool done = draw_picture_for_tests(page, row);
        ImGui::Render();
        const auto* data = ImGui::GetDrawData();
        CHECK(data->TotalVtxCount > 0);
        for (const auto* list : data->CmdLists)
            for (const auto& v : list->VtxBuffer) CHECK(v.pos.y > 550 && v.pos.y < 720);
        return done;
    };
    const auto key = [&](ImGuiKey k) {
        io.AddKeyEvent(k, true);
        const bool back = draw();
        io.AddKeyEvent(k, false);
        CHECK(!draw());
        return back;
    };
    CHECK(!draw());
    key(ImGuiKey_RightArrow);
    CHECK(play::ui_host()->settings().extras.hdr.mode == extras::HdrMode::On);  // locked
    for (int i = 0; i < 3; ++i) key(ImGuiKey_DownArrow);
    key(ImGuiKey_RightArrow);
    CHECK_EQ(play::ui_host()->settings().extras.hdr.peak_nits, 200.);
    key(ImGuiKey_LeftArrow);
    CHECK_EQ(play::ui_host()->settings().extras.hdr.peak_nits, 0.);
    key(ImGuiKey_GamepadDpadDown);
    key(ImGuiKey_GamepadDpadRight);
    CHECK_EQ(play::ui_host()->settings().extras.hdr.paper_white_nits, 80.);
    key(ImGuiKey_GamepadDpadLeft);
    CHECK_EQ(play::ui_host()->settings().extras.hdr.paper_white_nits, 0.);
    // In SDR the game slider is unavailable. The old UI nits control must stay untouched.
    const auto previous = extras::hdr_state();
    extras::HdrState hdr;
    extras::hdr_set_state(hdr);
    for (int i = 0; i < 3; ++i) key(ImGuiKey_DownArrow);
    key(ImGuiKey_RightArrow);
    CHECK_EQ(play::ui_host()->settings().extras.hdr.ui_nits, 0.);
    hdr.output = extras::OutputKind::Hdr10;
    hdr.game_pq = hdr.native_frame = true;
    extras::hdr_set_state(hdr);
    key(ImGuiKey_GamepadDpadRight);
    CHECK_EQ(play::ui_host()->settings().extras.hdr.ui_nits, 0.);
    key(ImGuiKey_LeftArrow);
    CHECK_EQ(play::ui_host()->settings().extras.hdr.ui_nits, 0.);
    ImGui::NewFrame();
    ImGui::SetNextWindowSize(io.DisplaySize);
    ImGui::Begin("Graphics");
    ImGui::LogToBuffer();
    pending_hdr_for_tests(edit.extras.hdr, edit.extras.hdr, true);
    CHECK(std::strstr(GImGui->LogBuffer.c_str(), "Use the game's Brightness menu") != nullptr);
    ImGui::LogFinish();
    ImGui::End();
    ImGui::Render();
    config_clear();
    row = 0;
    key(ImGuiKey_RightArrow);
    CHECK(play::ui_host()->settings().extras.hdr.mode == extras::HdrMode::Auto);
    key(ImGuiKey_RightArrow);
    CHECK(play::ui_host()->settings().extras.hdr.mode == extras::HdrMode::Off);
    key(ImGuiKey_RightArrow);
    CHECK(play::ui_host()->settings().extras.hdr.mode == extras::HdrMode::On);
    // Auto shares the same live calibration as On.
    hdr.output = extras::OutputKind::ScRgb;
    extras::hdr_set_state(hdr);
    edit = play::ui_host()->settings();
    edit.extras.hdr.mode = extras::HdrMode::Auto;
    edit.extras.hdr.format = extras::HdrFormat::ScRgb;
    play::ui_host()->apply(edit);
    const auto adjust = [&](const char* label) {
        row = 0;
        while (row < picture_count(page) && std::strcmp(picture_label(page, row), label)) ++row;
        REQUIRE(row < picture_count(page));
        key(ImGuiKey_RightArrow);
    };
    adjust("Highlights to peak");
    CHECK(!play::ui_host()->settings().extras.hdr.native_highlights);
    adjust("Highlight boost");
    CHECK_EQ(play::ui_host()->settings().extras.hdr.highlight_boost, 1.);
    adjust("Highlights to peak");
    adjust("Highlight boost");
    adjust("Wider colour");
    adjust("Shadow depth");
    const auto calibrated = play::ui_host()->settings().extras.hdr;
    CHECK(calibrated.native_highlights && !calibrated.gt_tonemap);
    CHECK_EQ(calibrated.highlight_boost, 1.1);
    CHECK_EQ(calibrated.gamut_expand, 0.05);
    CHECK_EQ(calibrated.sdr_gamma, 2.2);
    CHECK(pending_hdr_for_tests(edit.extras.hdr, calibrated).empty());
    // Start at Picture Filters and step to Shadows, leaving every other filter neutral.
    // The strip holds an absolute row, whereas picture_label takes a page-relative offset.
    const auto original_extras = extras::settings();
    page = PicturePage::Picture;
    row = -1;
    CHECK(!draw());
    int offset = 0;
    while (offset < picture_count(page) && std::strcmp(picture_label(page, offset), "Shadows")) {
        key(ImGuiKey_GamepadDpadDown);
        ++offset;
    }
    CHECK(offset < picture_count(page));
    for (float expected : {0.05f, 0.f, -0.05f, 0.f}) {
        key(expected > play::ui_host()->settings().extras.picture.shadows ? ImGuiKey_GamepadDpadRight : ImGuiKey_GamepadDpadLeft);
        play::apply_live_extras(play::ui_host()->settings().extras);
        const auto live = extras::picture_live();
        CHECK_EQ(live.shadows, expected);
        CHECK(live.active == (expected != 0));
        CHECK_EQ(live.exposure, 0.f);
        CHECK_EQ(live.highlights, 0.f);
    }
    extras::set_settings(original_extras);
    extras::hdr_set_state(previous);
    row = -1;
    key(ImGuiKey_DownArrow);
    key(ImGuiKey_RightArrow);
    CHECK_EQ(play::ui_host()->settings().extras.picture.contrast, 1.05);
    page = PicturePage::Filter;
    row = -1;
    key(ImGuiKey_RightArrow);
    CHECK(play::ui_host()->settings().extras.upscale.mode == extras::UpscaleMode::Fsr1);
    page = PicturePage::ColourBlind;
    row = -1;
    key(ImGuiKey_RightArrow);
    CHECK_EQ(play::ui_host()->settings().extras.picture.colour_blind, 1);
    key(ImGuiKey_DownArrow);
    key(ImGuiKey_LeftArrow);
    CHECK_EQ(option_for_tests("Filter Strength"), "95%");
    CHECK(key(ImGuiKey_GamepadFaceRight));
    CHECK(key(ImGuiKey_Escape));
    ImGui::DestroyContext();
    play::ui_host()->apply(original);
}

// Stand in for the game's option table and callbacks, using the same dispatch as the live menus.
NXTEST(native_ui_brightness_follows_the_game_and_never_edits_extended_nits) {
    Files files("");
    const auto saved = extras::settings();
    const auto previous = extras::hdr_state();
    const auto original = play::ui_host()->settings();
    const auto build = g_build;
    const auto id = game::main_build_id();
    auto edit = original;
    edit.extras.hdr.mode = extras::HdrMode::Auto;
    edit.extras.hdr.ui_nits = 170;
    play::ui_host()->apply(edit);
    extras::set_settings(edit.extras);
    extras::HdrState hdr;
    hdr.output = extras::OutputKind::Hdr10;
    hdr.game_pq = hdr.native_frame = true;
    extras::hdr_set_state(hdr);
    ImGui::CreateContext();
    auto& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = ImVec2(1280, 720);
    unsigned char* pixels;
    int w, h;
    io.Fonts->GetTexDataAsRGBA32(&pixels, &w, &h);
    static uint64_t key[2], table[5], record;
    static int value, writes;
    for (const char* version : {"DB93B0125F4850601D61C3EDDE012F8EB2ECFE77", "BDE67CF40E0FE77113188F3AA9D01DD545C6B536"}) {
        game::set_main_build_id(version);
        REQUIRE(build_select(mem::kMainBase));
        uint64_t owner[7]{};
        owner[6] = reinterpret_cast<uint64_t>(table);
        uint64_t state = reinterpret_cast<uint64_t>(owner);
        const uint64_t base = reinterpret_cast<uint64_t>(&state) - g_build.saveslot.kGameState;
        const auto& a = g_build.optmenu;
        ::Ctx ctx{};
        ctx.x[0] = 1234;
        const auto frame = [&] {
            brightness_frame_for_tests(&ctx, base);
            CHECK_EQ(ctx.x[0], 1234u);
        };
        fn_clear();
        fn_register(base + a.kOptionKey, [](::Ctx* c) {
            CHECK_EQ(c->x[0], 0x1du);
            c->x[0] = reinterpret_cast<uint64_t>(key);
        });
        fn_register(base + a.kFindOption, [](::Ctx* c) {
            CHECK_EQ(c->x[0], reinterpret_cast<uint64_t>(table));
            CHECK_EQ(c->x[1], reinterpret_cast<uint64_t>(key));
            c->x[0] = record;
        });
        fn_register(base + a.kGetUiBrightness, [](::Ctx* c) {
            CHECK_EQ(c->x[0], 0u);
            c->x[0] = value;
        });
        value = 5;
        writes = 0;
        record = 1;
        frame();
        CHECK_EQ(native_ui_brightness().level, -1); // setter missing
        fn_register(base + a.kSetUiBrightness, [](::Ctx* c) {
            CHECK(c->x[0] <= 10);
            value = static_cast<int>(c->x[0]);
            ++writes;
        });
        frame();
        CHECK_EQ(native_ui_brightness().level, 5);
        int row = 0;
        while (row < picture_count(PicturePage::Hdr) && std::strcmp(picture_label(PicturePage::Hdr, row), "UI brightness")) ++row;
        REQUIRE(row < picture_count(PicturePage::Hdr));
        const auto strip = [&](bool down) {
            io.AddKeyEvent(ImGuiKey_RightArrow, down);
            ImGui::NewFrame();
            CHECK(!draw_picture_for_tests(PicturePage::Hdr, row));
            ImGui::Render();
        };
        strip(false);
        for (int i = 0; i < 2; ++i) { strip(true); strip(false); }
        CHECK_EQ(native_ui_brightness().level, 7);
        CHECK_EQ(writes, 0);   // render thread never calls the setter
        frame();
        CHECK_EQ(value, 7);
        CHECK_EQ(writes, 1);
        value = 0;   // the original game's slider changed
        frame();
        CHECK_EQ(native_ui_brightness().level, 0);
        ImGui::NewFrame();
        ImGui::SetNextWindowSize(io.DisplaySize);
        ImGui::Begin("Graphics");
        ImGui::LogToBuffer();
        pending_hdr_for_tests(edit.extras.hdr, edit.extras.hdr, true);
        CHECK(std::strstr(GImGui->LogBuffer.c_str(), "0 / 10") != nullptr);
        ImGui::LogFinish();
        ImGui::End();
        ImGui::Render();
        // Focus the Native row inside F1's HDR table and step it as a keyboard user would.
        io.AddKeyEvent(ImGuiKey_RightArrow, true);
        ImGui::NewFrame();
        ImGui::Begin("Graphics");
        ImGui::SetFocusID(ImGui::GetIDWithSeed("##nativeUi", nullptr, ImGui::GetID("hdr")), ImGui::GetCurrentWindow());
        pending_hdr_for_tests(edit.extras.hdr, edit.extras.hdr, true);
        ImGui::End();
        ImGui::Render();
        io.AddKeyEvent(ImGuiKey_RightArrow, false);
        frame();
        CHECK_EQ(value, 1);
        set_native_ui_brightness(native_ui_brightness(), 10);
        frame();
        CHECK_EQ(value, 10);
        set_native_ui_brightness(native_ui_brightness(), 6);
        value = 2;   // a concurrent change from the original menu wins
        frame();
        CHECK_EQ(native_ui_brightness().level, 2);
        set_native_ui_brightness(native_ui_brightness(), 8);
        record = 2;  // loading another save with the same level
        frame();
        CHECK_EQ(value, 2);
        set_native_ui_brightness(native_ui_brightness(), 9);
        record = 0;
        frame();
        CHECK_EQ(native_ui_brightness().level, -1);
        record = 3;
        frame();
        set_native_ui_brightness(native_ui_brightness(), 4);
        auto off = edit.extras;
        off.hdr.mode = extras::HdrMode::Off;
        extras::set_settings(off);   // still draining the last Native frames
        frame();
        CHECK_EQ(native_ui_brightness().level, -1);
        CHECK_EQ(value, 2);
        CHECK_EQ(writes, 3);
        extras::set_settings(edit.extras);
        CHECK_EQ(play::ui_host()->settings().extras.hdr.ui_nits, 170.);
        fn_clear();
    }
    ImGui::DestroyContext();
    g_build = build;
    game::set_main_build_id(id);
    play::ui_host()->apply(original);
    extras::set_settings(saved);
    extras::hdr_set_state(previous);
}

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
        CHECK((log.find("controls.ini") != std::string::npos) == extras::vendor_upscalers_built());   // without DLSS there is no such row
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

NXTEST(water_reflections_use_the_startup_limit_even_before_the_first_scene) {
    Files files("[fefw]\nreflections = full\n");
    detail_install();
    config_set("fefw", "reflections", "off");
    CHECK_EQ(detail_water_limit, 128u);
    detail_install();
    config_set("fefw", "reflections", "reduced");
    CHECK_EQ(detail_water_limit, 0u);
    detail_install();
    config_set("fefw", "reflections", "full");
    CHECK_EQ(detail_water_limit, 8u);
    detail_install();
}

NXTEST(preset_warns_about_a_fixed_render_size_without_changing_it) {
    Files files("[fefw]\nrender = 1920x1080\noutput = 3440x1440\n");
    const char* help = "";
    CHECK_EQ(option_for_tests("Graphics Preset", 1, &help), "High");
    CHECK(std::strstr(help, "F1") && std::strstr(help, "Fixed render size") && std::strstr(help, "Game"));
    CHECK_EQ(config_get_str("fefw", "render"), "1920x1080");
    config_set("fefw", "render", "");
    option_for_tests("Graphics Preset", 0, &help);
    CHECK(!std::strstr(help, "Fixed render size"));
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
    CHECK_EQ(config_get_str("dlss", "preset"), extras::vendor_upscalers_built() ? "default" : "j");   // a menu without DLSS leaves its model alone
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
