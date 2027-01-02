// SPDX-License-Identifier: GPL-3.0-or-later
// The ImGui overlay: toggle key through the input queue, which events it consumes, relative mouse released while it is shown and
// restored when hidden, extra panels, the configured toggle key.
#include "nxrt/os/os.h"
#include <SDL3/SDL.h>
#include <filesystem>
#include <thread>

#include <clocale>
#include <string>

#include "gfx_test_util.h"
#include "test_platform.h"
#include "nxrt/config.h"
#include "nxrt/game.h"
#include "nxrt/extras.h"
#include "nxrt/hooks.h"
#include "nxrt/input_source.h"
#include "nxrt/kernel.h"
#include "nxrt/play.h"
#include "nxrt/overlay.h"
#include "nxrt/config.h"
#include "nxrt/mod_notice.h"
#include "nxrt/own_scene.h"
#include "nxrt/menu_i18n.h"
#include "nxrt/services_api.h"
#include "play/play_engine.h"
#include "play/play_game.h"
#include "play/play_ui.h"
NXTEST_GROUP(gfx_overlay)

namespace nxrt::play {
void swap_overlay_for_tests(std::unique_ptr<gfx::Overlay>& overlay);
}

using namespace gfxtest;

NXTEST(renderer_view_key_respects_active_capture_and_menu_keys) {
    using nxrt::gfx::renderer_key_available;
    CHECK(renderer_key_available(SDL_SCANCODE_F7, SDL_SCANCODE_F1, SDL_SCANCODE_F8, SDL_SCANCODE_UNKNOWN));
    for (int key : {SDL_SCANCODE_UNKNOWN, SDL_SCANCODE_F1, SDL_SCANCODE_F8, SDL_SCANCODE_F7})
        CHECK(!renderer_key_available(key, SDL_SCANCODE_F1, SDL_SCANCODE_F8, SDL_SCANCODE_F7));
    CHECK(renderer_key_available(SDL_SCANCODE_F9, SDL_SCANCODE_F1, SDL_SCANCODE_F8, SDL_SCANCODE_F7));
}

namespace {

struct Rig {
    std::unique_ptr<Device> dev;
    std::unique_ptr<Renderer> rend;
    FrameLimiter limiter;
    std::unique_ptr<Overlay> overlay;
    bool window = false;

    bool make(bool with_window, bool swapchain = false) {
        window = with_window;
        if (window) {
            if (!platform::init()) return false;
            platform::WindowDesc wd;
            wd.hidden = true;
            if (!platform::create_window(wd)) return false;
        }
        DeviceDesc dd;
        dd.validation = 1;
        dd.headless = swapchain ? 0 : 1;
        dev = Device::create(dd);
        if (!dev) return false;
        RendererDesc rd;
        rd.headless_width = 800;
        rd.headless_height = 450;
        rend = Renderer::create(*dev, rd);
        if (!rend) return false;
        Overlay::Context oc;
        oc.device = dev.get();
        oc.renderer = rend.get();
        oc.limiter = &limiter;
        oc.has_window = window;
        overlay = Overlay::create(oc);
        if (!overlay) return false;
        overlay->install_on_renderer();
        return true;
    }

    // One frame: the overlay draws inside end_frame when visible.
    void frame() {
        FrameInfo fi;
        if (!rend->begin_frame(&fi)) return;
        VkClearColorValue clear = {{0.1f, 0.1f, 0.1f, 1.f}};
        VkImageSubresourceRange rng = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        (void)clear; (void)rng;
        VkRenderingAttachmentInfo att = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        att.imageView = fi.view;
        att.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        att.clearValue.color = clear;
        VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea = {{0, 0}, fi.extent};
        ri.layerCount = 1;
        ri.colorAttachmentCount = 1;
        ri.pColorAttachments = &att;
        vkCmdBeginRendering(fi.cmd, &ri);
        vkCmdEndRendering(fi.cmd);
        rend->end_frame();
    }

    ~Rig() {
        overlay.reset();
        rend.reset();
        dev.reset();
        if (window) {
            platform::destroy_window();
            platform::shutdown();
        }
    }
};

input::Event key(int scancode, bool down, bool repeat = false) {
    input::Event e;
    e.type = down ? input::EventType::KeyDown : input::EventType::KeyUp;
    e.flags = repeat ? input::kFlagRepeat : 0;
    e.u.key.scancode = scancode;
    return e;
}

input::Event motion(float x, float y) {
    input::Event e;
    e.type = input::EventType::MouseMotion;
    e.u.motion.x = x;
    e.u.motion.y = y;
    return e;
}

}  // namespace

NXTEST(bad_font_path_falls_back_to_another_face) {
    nxrt::config_set("gfx", "ui_font", "missing-\xff.ttf");
#ifdef _WIN32
    // the game runs with UTF-8 as its code page, where this name is not valid text; a western one would accept it
    const std::string before = std::setlocale(LC_ALL, nullptr);
    CHECK(std::setlocale(LC_ALL, ".UTF8") != nullptr);
#endif
    Rig rig;
    const bool made = rig.make(false);
#ifdef _WIN32
    std::setlocale(LC_ALL, before.c_str());
#endif
    nxrt::config_set("gfx", "ui_font", "");
    CHECK(made);
}

NXTEST(toggle_key_through_the_input_queue) {
    Rig rig;
    REQUIRE(rig.make(false));
    Overlay& o = *rig.overlay;
    CHECK_EQ(o.toggle_scancode(), static_cast<int>(SDL_SCANCODE_F1));
    CHECK(!o.visible());
    CHECK(!o.wants_input());
    CHECK(!o.handle_event(key(SDL_SCANCODE_A, true)));          // hidden: nothing consumed
    CHECK(!o.handle_event(motion(30, 30)));
    CHECK(o.handle_event(key(SDL_SCANCODE_F1, true)));          // the toggle key is consumed
    CHECK(o.visible());
    CHECK(o.handle_event(key(SDL_SCANCODE_F1, true, true)));    // auto-repeat: consumed, no second toggle
    CHECK(o.visible());
    CHECK(o.handle_event(key(SDL_SCANCODE_F1, false)));         // release: consumed too
    CHECK(o.visible());
    CHECK(o.handle_event(key(SDL_SCANCODE_F1, true)));
    CHECK(!o.visible());
    // the same through the real queue
    input::queue_clear();
    input::queue_push(key(SDL_SCANCODE_F1, true));
    input::Event e;
    while (input::queue_pop(&e)) o.handle_event(e);
    CHECK(o.visible());
    rig.frame();
    CHECK(o.frames_drawn() >= 1);
}

NXTEST(hdr_on_starts_with_the_game_pq_window) {
    using namespace nxrt::extras;
    const auto saved = settings();
    const auto state = hdr_state();
    auto edit = saved;
    edit.hdr.mode = HdrMode::On;
    edit.hdr.gt_tonemap = true;  // legacy controls.ini
    edit.hdr.ui_nits = 140;
    set_settings(edit);
    {
        Rig rig;
        CHECK(rig.make(false));
        CHECK(hdr_game_pq() && !hdr_scene_active());
        CHECK(!hdr_ui_split(hdr_state()));
    }
    set_settings(saved);
    hdr_set_state(state);
}

NXTEST(overlay_survives_live_hdr_signal_and_mode_changes) {
    using namespace nxrt::extras;
    struct Restore {
        Settings saved = settings();
        HdrState state = hdr_state();
        ~Restore() { set_settings(saved); hdr_set_state(state); }
    } restore;
    auto edit = restore.saved;
    edit.hdr.mode = HdrMode::Off;
    set_settings(edit);
    Rig rig;
    REQUIRE(rig.make(false));
    rig.overlay->set_visible(true);
    const auto show = [&](HdrMode mode, HdrFormat signal, OutputKind expected) {
        edit.hdr.mode = mode;
        edit.hdr.format = signal;
        set_settings(edit);
        rig.rend->refresh_hdr_output();
        const auto before = rig.overlay->frames_drawn();
        rig.frame();
        CHECK(rig.overlay->frames_drawn() > before);
        CHECK(rig.rend->output_kind() == expected);
        CHECK(hdr_state().output == expected);
        CHECK(!hdr_scene_active());
        CHECK(hdr_game_pq() == (expected != OutputKind::Sdr8));
    };
    show(HdrMode::On, HdrFormat::Hdr10, OutputKind::Hdr10);
    show(HdrMode::On, HdrFormat::Auto, OutputKind::Hdr10);
    show(HdrMode::On, HdrFormat::ScRgb, OutputKind::ScRgb);
    // Auto has no HDR display in headless mode. Hold the output until queued PQ frames drain.
    hdr_note_native_frame(true);
    edit.hdr.mode = HdrMode::Auto;
    set_settings(edit);
    rig.rend->refresh_hdr_output();
    hdr_note_native_frame(true);
    rig.frame();
    CHECK(!hdr_game_pq() && hdr_state().native_frame);
    CHECK(rig.rend->output_kind() == OutputKind::ScRgb);
    hdr_note_native_frame(false);
    rig.frame();
    CHECK(rig.rend->output_kind() == OutputKind::Sdr8);
    CHECK(!hdr_state().native_frame);
    show(HdrMode::On, HdrFormat::Auto, OutputKind::Hdr10);
    CHECK(hdr_game_pq());
    hdr_note_native_frame(true);
    show(HdrMode::On, HdrFormat::ScRgb, OutputKind::ScRgb);
    CHECK(hdr_game_pq() && hdr_state().native_frame);
    show(HdrMode::On, HdrFormat::Hdr10, OutputKind::Hdr10);
    CHECK(hdr_game_pq() && hdr_state().native_frame);
    hdr_note_native_frame(false);
    show(HdrMode::Off, HdrFormat::Auto, OutputKind::Sdr8);
    CHECK(!hdr_game_pq());
    CHECK_EQ(rig.dev->validation_stats().errors, 0ull);
}

namespace {
// Simulate a minimised surface followed by one transient failure while the SDL window remains drawable.
struct UnstableSurface {
    static inline PFN_vkGetPhysicalDeviceSurfaceCapabilitiesKHR real;
    static inline int calls;
    static VKAPI_ATTR VkResult VKAPI_CALL query(VkPhysicalDevice pd, VkSurfaceKHR surface, VkSurfaceCapabilitiesKHR* caps) {
        if (++calls == 2) return VK_ERROR_INITIALIZATION_FAILED;
        const auto result = real(pd, surface, caps);
        if (result == VK_SUCCESS && calls == 1) caps->currentExtent = {0, 0};
        return result;
    }
    UnstableSurface() {
        calls = 0;
        real = vkGetPhysicalDeviceSurfaceCapabilitiesKHR;
        vkGetPhysicalDeviceSurfaceCapabilitiesKHR = query;
    }
    ~UnstableSurface() { vkGetPhysicalDeviceSurfaceCapabilitiesKHR = real; }
};
}  // namespace

NXTEST(live_hdr_window_swapchain_round_trip) {
    REQUIRE_DISPLAY();
    namespace ex = nxrt::extras;
    struct Restore {
        ex::Settings saved = ex::settings();
        ex::HdrState state = ex::hdr_state();
        ~Restore() { ex::set_settings(saved); ex::hdr_set_state(state); }
    } restore;
    auto edit = restore.saved;
    edit.hdr.mode = ex::HdrMode::Off;
    ex::set_settings(edit);
    Rig rig;
    REQUIRE(rig.make(true, true));
    rig.overlay->set_visible(true);
    const auto show = [&](ex::HdrMode mode, ex::HdrFormat format = ex::HdrFormat::Auto) {
        edit.hdr.mode = mode;
        edit.hdr.format = format;
        ex::set_settings(edit);
        rig.rend->refresh_hdr_output();
        const auto before = rig.overlay->frames_drawn();
        for (int i = 0; i < 3; ++i) rig.frame();
        const auto hs = ex::hdr_state();
        CHECK_EQ(hs.output, rig.rend->output_kind());
        CHECK(!hs.scene_hdr);
        CHECK(hs.game_pq == (hs.output != ex::OutputKind::Sdr8));
        if (mode == ex::HdrMode::Off || (mode == ex::HdrMode::Auto && !hs.display_hdr)) CHECK(hs.output == ex::OutputKind::Sdr8);
        CHECK(rig.overlay->frames_drawn() > before);
        std::printf("    mode %d, active %s\n", int(mode), ex::output_kind_name(hs.output));
    };
    show(ex::HdrMode::On);
    const auto forced = ex::hdr_state().output;
    ex::hdr_note_native_frame(true);
    show(ex::HdrMode::On, ex::HdrFormat::ScRgb);
    CHECK(ex::hdr_state().native_frame == ex::hdr_game_pq());
    show(ex::HdrMode::On, ex::HdrFormat::Hdr10);
    ex::hdr_note_native_frame(false);
    show(ex::HdrMode::Auto);
    CHECK(ex::hdr_state().output == (ex::hdr_state().display_hdr ? forced : ex::OutputKind::Sdr8));
    const auto automatic = ex::hdr_state().output;
    // Re-query the actual monitor on SDL notifications, without changing the user's OS settings.
    for (auto event : {SDL_EVENT_WINDOW_DISPLAY_CHANGED, SDL_EVENT_WINDOW_HDR_STATE_CHANGED}) {
        const auto serial = platform::display_hdr_serial();
        const auto metadata = ex::hdr_state().metadata_serial;
        SDL_Event e{};
        e.type = event;
        REQUIRE(SDL_PushEvent(&e));
        platform::pump_events(false);
        CHECK(platform::display_hdr_serial() != serial);
        rig.frame();
        CHECK(ex::hdr_state().metadata_serial != metadata);
        CHECK(ex::hdr_state().output == automatic);
    }
    show(ex::HdrMode::Off);
    if (forced != ex::OutputKind::Sdr8) {
        {
            UnstableSurface surface;
            show(ex::HdrMode::On);
            CHECK(surface.calls >= 3);
            CHECK_EQ(rig.rend->output_kind(), forced);
        }
        show(ex::HdrMode::Off);
    }
    // Without the output pass the original present pipeline can only draw to its startup format.
    rig.rend->set_hdr_switching_enabled(false);
    const auto serial = ex::hdr_state().metadata_serial;
    edit.hdr.mode = ex::HdrMode::On;
    ex::set_settings(edit);
    rig.rend->refresh_hdr_output();
    SDL_Event event{};
    event.type = SDL_EVENT_WINDOW_HDR_STATE_CHANGED;
    REQUIRE(SDL_PushEvent(&event));
    platform::pump_events(false);
    rig.frame();
    CHECK_EQ(ex::hdr_state().metadata_serial, serial);
    CHECK_EQ(rig.rend->output_kind(), ex::OutputKind::Sdr8);
    CHECK_EQ(rig.dev->validation_stats().errors, 0ull);
}

NXTEST(settings_selection_expires_even_if_closed_before_the_first_frame) {
    Rig rig;
    REQUIRE(rig.make(false));
    Overlay& o = *rig.overlay;
    o.show_settings(3);
    CHECK(o.visible());
    CHECK_EQ(o.settings_selection(), 3);
    const auto first = o.opening();
    o.set_visible(false);
    o.handle_event(key(SDL_SCANCODE_F1, true));
    CHECK(o.visible());
    CHECK(o.opening() != first);
    CHECK_EQ(o.settings_selection(), -1);
}

NXTEST(mouse_is_wanted_only_over_the_menu) {
    // ImGui decides hover while it builds a frame: the pointer position goes in with the event, the answer is there after the next
    // drawn frame (wants_mouse), and button events are consumed on that state.
    Rig rig;
    REQUIRE(rig.make(false));
    Overlay& o = *rig.overlay;
    o.set_visible(true);
    // ImGui learns where its window is: the folded Diagnostics window at the top right (overlay.cpp build_ui: 420 wide, 16 from the top
    // and right edges of the 800 x 450 frame, so x 364..784), its title bar from y 16
    for (int i = 0; i < 3; ++i) rig.frame();
    o.handle_event(motion(600, 24));
    rig.frame();
    std::printf("    pointer over the menu: wants_mouse %d\n", o.wants_mouse());
    CHECK(o.wants_mouse());
    input::Event click;
    click.type = input::EventType::MouseButtonDown;
    click.u.button = {1, 1, 600.f, 24.f};
    CHECK(o.handle_event(click));               // a click on the menu is the menu's
    click.type = input::EventType::MouseButtonUp;
    CHECK(o.handle_event(click));
    o.handle_event(motion(780, 430));           // bottom right corner: nothing there
    for (int i = 0; i < 4; ++i) rig.frame();    // ImGui trickles queued mouse events in, one change per frame
    std::printf("    pointer outside the menu: wants_mouse %d\n", o.wants_mouse());
    CHECK(!o.wants_mouse());
    click.type = input::EventType::MouseButtonDown;
    click.u.button = {1, 1, 780.f, 430.f};
    CHECK(!o.handle_event(click));              // the game gets it
    click.type = input::EventType::MouseButtonUp;
    CHECK(!o.handle_event(click));
    for (int i = 0; i < 3; ++i) rig.frame();
    input::Event w;
    w.type = input::EventType::MouseWheel;
    w.u.wheel.dy = 1.f;
    CHECK(!o.handle_event(w));
    o.set_visible(false);
    CHECK(!o.wants_mouse());
    CHECK(!o.handle_event(motion(600, 24)));    // hidden: nothing is consumed
}

NXTEST(relative_mouse_is_released_while_shown_and_restored_when_hidden) {
    REQUIRE_DISPLAY();
    Rig rig;
    REQUIRE(rig.make(true));
    Overlay& o = *rig.overlay;
    REQUIRE(platform::set_relative_mouse(true));
    CHECK(platform::relative_mouse());
    o.set_visible(true);
    CHECK(!platform::relative_mouse());      // the menu needs the pointer
    o.set_visible(false);
    CHECK(platform::relative_mouse());       // and the game gets raw aim back
    // a game that was not in relative mode stays out of it
    platform::set_relative_mouse(false);
    o.set_visible(true);
    o.set_visible(false);
    CHECK(!platform::relative_mouse());
}

NXTEST(extra_panels_run_only_while_the_overlay_is_visible) {
    Rig rig;
    REQUIRE(rig.make(false));
    Overlay& o = *rig.overlay;
    int runs = 0;
    o.add_panel("extra panel", [&] { ++runs; });
    rig.frame();
    rig.frame();
    CHECK_EQ(runs, 0);
    o.set_visible(true);
    rig.frame();
    rig.frame();
    CHECK_EQ(runs, 2);
    o.set_visible(false);
    rig.frame();
    CHECK_EQ(runs, 2);
    CHECK_EQ(rig.dev->validation_stats().errors, 0ull);
    CHECK_EQ(rig.dev->validation_stats().warnings, 0ull);
}

NXTEST(comparison_note_follows_the_view_then_expires) {
    nxrt::os::setenv_utf8("NXRT_GFX_OWN_RENDERER", "1");
    nxrt::os::setenv_utf8("NXRT_GFX_OWN_RENDERER_KEY", "F9");
    own::configure();
    Rig rig;
    const bool ok = rig.make(false);
    nxrt::os::unsetenv_utf8("NXRT_GFX_OWN_RENDERER_KEY");
    nxrt::os::unsetenv_utf8("NXRT_GFX_OWN_RENDERER");
    REQUIRE(ok);
    modnotice::reset_for_tests();
    modnotice::View note;
    const std::string prefix = std::string(tr("3D Renderer")) + ": ";
    for (auto view : {own::View::Game, own::View::Split, own::View::Own}) {
        CHECK(rig.overlay->handle_event(key(SDL_SCANCODE_F9, true)));
        CHECK(rig.overlay->handle_event(key(SDL_SCANCODE_F9, true, true)));
        CHECK(rig.overlay->handle_event(key(SDL_SCANCODE_F9, false)));
        CHECK(own::view() == view);
        CHECK(modnotice::poll(0.1, note));
        CHECK(note.owner == modnotice::kHostOwner && note.text.starts_with(prefix));
        CHECK((note.text.find("F9") != std::string::npos) == (view == own::View::Game));
        if (view == own::View::Game) CHECK(note.text.starts_with(prefix + "Game"));
        if (view == own::View::Split) CHECK_EQ(note.text, prefix + tr("{renderer} (left) | Game (right)"));
        if (view == own::View::Own) CHECK_EQ(note.text, prefix + tr("{renderer}"));
        CHECK(note.text.find("{renderer}") == std::string::npos);
    }
    CHECK(modnotice::poll(1.8, note));
    CHECK(!modnotice::poll(0.2, note));
    own::cannot_start(true, own::StartProblem::Device);
    CHECK(rig.overlay->handle_event(key(SDL_SCANCODE_F9, true)));
    CHECK(modnotice::poll(0.1, note));
    CHECK_EQ(note.text, prefix + tr("Game stays on. {renderer} could not start."));
    own::disable();
    modnotice::reset_for_tests();
}

NXTEST(renderer_shortcuts_yield_to_player_keys_and_follow_remaps) {
    nxtest::set_env("NXRT_GFX_OWN_RENDERER", "1");
    nxtest::set_env("NXRT_GFX_OWN_MARK_KEY", "Escape");
    own::configure();
    Rig rig;
    const bool ok = rig.make(false);
    nxtest::set_env("NXRT_GFX_OWN_MARK_KEY", "");
    nxtest::set_env("NXRT_GFX_OWN_RENDERER", "");
    REQUIRE(ok);
    auto& o = *rig.overlay;
    own::set_view(own::View::Game);
    play::Settings s;
    s.bindings = {{{play::InKind::Key, SDL_SCANCODE_F7}, play::Ctx::All, play::Act::BtnA},
                  {{play::InKind::Key, SDL_SCANCODE_ESCAPE}, play::Ctx::Menu, play::Act::BtnB}};
    play::Engine engine(s);
    o.set_player_keys(s);
    CHECK_EQ(o.blocked_comparison_key(), SDL_SCANCODE_F7);
    CHECK_EQ(o.blocked_mark_key(), SDL_SCANCODE_ESCAPE);
    uint64_t now = 0;
    for (const auto& b : s.bindings) {
        const int sc = b.in.code;
        if (!o.handle_event(key(sc, true))) engine.key(sc, true, ++now);
        CHECK(engine.act_active(b.act, ++now));
        CHECK(!o.handle_event(key(sc, true, true)));
        if (!o.handle_event(key(sc, false))) engine.key(sc, false, ++now);
        CHECK(!engine.input_held(b.in));
    }
    CHECK(own::view() == own::View::Game);
    CHECK(!o.handle_event(key(SDL_SCANCODE_F7, true)));
    s.bindings.clear();
    o.set_player_keys(s);
    CHECK(!o.blocked_comparison_key() && !o.blocked_mark_key());
    CHECK(!o.handle_event(key(SDL_SCANCODE_F7, true, true)));
    CHECK(!o.handle_event(key(SDL_SCANCODE_F7, false)));
    CHECK(o.handle_event(key(SDL_SCANCODE_ESCAPE, true)));
    CHECK(o.handle_event(key(SDL_SCANCODE_ESCAPE, false)));
    CHECK(o.handle_event(key(SDL_SCANCODE_F7, true)));
    CHECK(o.handle_event(key(SDL_SCANCODE_F7, true, true)));
    CHECK(o.handle_event(key(SDL_SCANCODE_F7, false)));
    CHECK(own::view() == own::View::Split);
    own::cannot_start(true, own::StartProblem::Device);
    s.fps.key = {play::InKind::Key, SDL_SCANCODE_F7};
    o.set_player_keys(s);
    CHECK(!o.handle_event(key(SDL_SCANCODE_F7, true)));
    own::disable();
    modnotice::reset_for_tests();
}

NXTEST(renderer_keys_respect_the_frame_counter_and_screenshot) {
    for (bool enabled : {false, true}) {
        nxtest::set_env("NXRT_GFX_OWN_RENDERER", enabled ? "1" : "0");
        nxtest::set_env("NXRT_GFX_OWN_RENDERER_KEY", "F2");
        nxtest::set_env("NXRT_GFX_OWN_MARK_KEY", "F12");
        own::configure();
        Rig rig;
        const bool ok = rig.make(false);
        nxtest::set_env("NXRT_GFX_OWN_MARK_KEY", "");
        nxtest::set_env("NXRT_GFX_OWN_RENDERER_KEY", "");
        nxtest::set_env("NXRT_GFX_OWN_RENDERER", "");
        REQUIRE(ok);
        auto& o = *rig.overlay;
        play::Settings s;
        for (int i = 0; i < 2; ++i) {
            o.set_player_keys(s);
            CHECK_EQ(o.blocked_comparison_key(), enabled ? SDL_SCANCODE_F2 : 0);
            CHECK_EQ(o.blocked_mark_key(), enabled ? SDL_SCANCODE_F12 : 0);
            CHECK(!o.handle_event(key(SDL_SCANCODE_F2, true)));
            CHECK(!o.handle_event(key(SDL_SCANCODE_F12, true)));
            std::swap(s.fps.key, s.shot.key);
        }
        s.fps.key = s.shot.key = {};
        o.set_player_keys(s);
        CHECK(!o.blocked_comparison_key() && !o.blocked_mark_key());
        own::disable();
    }
}

NXTEST(keyboard_dialog_gets_return_and_escape_before_renderer_keys) {
    namespace sk = services::swkbdui;
    nxtest::set_env("NXRT_GFX_OWN_RENDERER", "1");
    nxtest::set_env("NXRT_GFX_OWN_RENDERER_KEY", "Return");
    nxtest::set_env("NXRT_GFX_OWN_MARK_KEY", "Escape");
    own::configure();
    Rig rig;
    const bool ok = rig.make(false);
    nxtest::set_env("NXRT_GFX_OWN_MARK_KEY", "");
    nxtest::set_env("NXRT_GFX_OWN_RENDERER_KEY", "");
    nxtest::set_env("NXRT_GFX_OWN_RENDERER", "");
    REQUIRE(ok);
    own::set_view(own::View::Game);
    for (int sc : {SDL_SCANCODE_RETURN, SDL_SCANCODE_ESCAPE}) {
        std::string text;
        bool accepted = false;
        std::thread ask([&] { accepted = sk::ask({}, &text); });
        while (!sk::pending(nullptr)) nxtest::sleep_ms(1);
        CHECK(rig.overlay->handle_event(key(sc, true)));
        CHECK(!sk::pending(nullptr));
        sk::answer(sk::pending(nullptr), false, "");
        ask.join();
        CHECK(accepted == (sc == SDL_SCANCODE_RETURN));
        CHECK(own::view() == own::View::Game);
    }
    own::disable();
    modnotice::reset_for_tests();
}

NXTEST(configured_toggle_key) {
    nxrt::os::setenv_utf8("NXRT_GFX_OVERLAY_KEY", "F9");
    Rig rig;
    const bool ok = rig.make(false);
    nxrt::os::unsetenv_utf8("NXRT_GFX_OVERLAY_KEY");
    REQUIRE(ok);
    Overlay& o = *rig.overlay;
    CHECK_EQ(o.toggle_scancode(), static_cast<int>(SDL_SCANCODE_F9));
    CHECK(!o.handle_event(key(SDL_SCANCODE_F1, true)));
    CHECK(!o.visible());
    CHECK(o.handle_event(key(SDL_SCANCODE_F9, true)));
    CHECK(o.visible());
    o.set_toggle_scancode(SDL_SCANCODE_GRAVE);
    CHECK(o.handle_event(key(SDL_SCANCODE_GRAVE, true)));
    CHECK(!o.visible());
}

NXTEST(menu_changes_are_applied_between_frames) {
    // The menu cannot recreate the swapchain in the middle of a frame; apply_pending() does it before the next one.
    Rig rig;
    REQUIRE(rig.make(false));
    Overlay& o = *rig.overlay;
    o.set_visible(true);
    rig.frame();
    const uint64_t creates = rig.rend->stats().swapchain_creates;
    o.apply_pending();   // nothing pending: nothing happens
    CHECK_EQ(rig.rend->stats().swapchain_creates, creates);
    CHECK_EQ(rig.dev->validation_stats().errors, 0ull);
}

NXTEST(blocked_name_entry_releases_held_inputs_and_gets_keys_before_capture_and_shortcuts) {
    namespace sk = services::swkbdui;
    const auto* gp = game::info().play;
    REQUIRE(gp && gp->frame_update);
    Rig rig;
    REQUIRE(rig.make(false));
    const auto file = std::filesystem::temp_directory_path() / ("nxrt_prompt_" + std::to_string(nxtest::process_id()) + ".ini");
    config_set("play", "controls", file.string().c_str());
    config_set("play", "game_base", "0x5B00000000");
    REQUIRE(platform::init({false}));   // no physical pads in the prompt
    REQUIRE(play::start({}));
    play::swap_overlay_for_tests(rig.overlay);
    auto* host = play::ui_host();
    auto s = host->settings();
    s.bindings = {{{play::InKind::Key, SDL_SCANCODE_K}, play::Ctx::All, play::Act::BtnA},
                  {{play::InKind::Mouse, 2}, play::Ctx::All, play::Act::BtnB}};
    s.fps.key = {play::InKind::Key, SDL_SCANCODE_RETURN};
    s.shot.key = {play::InKind::Key, SDL_SCANCODE_ESCAPE};
    host->apply(s);
    input::queue_clear();
    for (bool capture : {true, false}) {
        for (int sc : {SDL_SCANCODE_RETURN, SDL_SCANCODE_ESCAPE}) {
            input::Event mouse{};
            mouse.type = input::EventType::MouseButtonDown;
            mouse.u.button.button = 2;
            input::queue_push(mouse);
            input::queue_push(key(SDL_SCANCODE_K, true));
            ::Ctx c{};
            nx_hook_entry(&c, 0x5B00000000ull + gp->frame_update);
            CHECK_EQ(host->status().out.buttons, hid::btn(hid::kBtnA) | hid::btn(hid::kBtnB));
            if (capture) host->begin_capture();
            std::string text;
            bool accepted = false;
            std::thread ask([&] { accepted = sk::ask({}, &text); });
            while (!sk::pending(nullptr)) nxtest::sleep_ms(1);
            input::queue_push(key(SDL_SCANCODE_K, false));
            input::queue_push(key(sc, true));
            kernel::sleep_ns(20000000);   // blocked hook pumps the prompt without another frame
            CHECK(!sk::pending(nullptr));
            sk::answer(sk::pending(nullptr), false, "");
            ask.join();
            CHECK(accepted == (sc == SDL_SCANCODE_RETURN));
            CHECK(host->capturing() == capture);
            CHECK(host->settings().fps.show == s.fps.show);
            CHECK_EQ(host->status().out.buttons, 0ull);
            host->cancel_capture();
            mouse.type = input::EventType::MouseButtonUp;
            input::queue_push(mouse);
            input::queue_push(key(sc, false));
            nx_hook_entry(&c, 0x5B00000000ull + gp->frame_update);
        }
    }
    play::swap_overlay_for_tests(rig.overlay);
    play::stop();
    platform::shutdown();
    config_clear();
    std::filesystem::remove(file);
}
