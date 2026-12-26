// SPDX-License-Identifier: GPL-3.0-or-later
// The optional NXP interfaces this runtime answers (src/services/mod_nxp_input.cpp,
// src/services/mod_nxp_capture.cpp): exclusive input ownership with recovery, and
// a serialized capture queue with request ids and status.
//
// This is the host-side rule. The end-to-end path (a hold actually stopping input,
// a capture producing a PNG of the presented frame) lives in the play layer and is
// not exercised here.
// Ported from EmblemWeave (github.com/XiONDiGiTaL/EmblemWeave, commit 2edf96c, GPL-3.0-or-later) by XiØN; adapted to this runtime.
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "nxrt/extras.h"
#include "nxrt/mod_api.h"
#include "nxrt/mod_interfaces.h"
#include "nxrt/mod_nxp.h"
#include "nxrt/render_status.h"
#include "nxrt/services_api.h"
#include "nxrt/services.h"
#include "test_framework.h"

NXTEST_GROUP(nxmod_nxp)

using namespace nxrt::nxmod;

namespace {

struct FakeSink {
    std::vector<std::string> paths;
    std::vector<nxp::CaptureDone> dones;
    bool accept = true;

    bool operator()(const std::string& path, nxp::CaptureDone done) {
        if (!accept) return false;
        paths.push_back(path);
        dones.push_back(std::move(done));
        return true;
    }
};

}  // namespace

NXTEST(input_hold_is_exclusive_idempotent_and_recoverable) {
    nxp::input_release_all();
    CHECK(nxp::input_valid_id("org.xion.trinity.core"));
    CHECK(!nxp::input_valid_id(nullptr));
    CHECK(!nxp::input_valid_id("has space"));
    CHECK(!nxp::input_captured());

    CHECK(nxp::input_hold("mod.one"));
    CHECK(nxp::input_captured());
    CHECK_EQ(nxp::input_owner(), std::string("mod.one"));

    CHECK(!nxp::input_hold("mod.two"));          // exclusive
    CHECK_EQ(nxp::input_owner(), std::string("mod.one"));
    CHECK(nxp::input_hold("mod.one"));           // idempotent

    nxp::input_release("mod.two");               // not the owner: no effect
    CHECK(nxp::input_captured());
    nxp::input_release("mod.one");               // one release ends it, even after two holds
    CHECK(!nxp::input_captured());

    CHECK(nxp::input_hold("mod.two"));
    nxp::input_release_all();                    // shutdown never leaves input captured
    CHECK(!nxp::input_captured());
    CHECK(nxp::input_owner().empty());
}

NXTEST(input_table_serves_the_gate) {
    nxp::input_release_all();
    const nxp::InputTable* t = nxp::input_table();
    REQUIRE(t != nullptr);
    CHECK_EQ(t->size, nxp::kInputSize);
    CHECK_EQ(t->version, nxp::kVersion);
    REQUIRE(t->hold != nullptr);
    REQUIRE(t->release != nullptr);
    CHECK(t->mouse_delta == nullptr);
    CHECK(t->pad != nullptr && t->key_down != nullptr);   // backed by the play-layer snapshot
    CHECK_EQ(t->key_down(62), 0);                         // no snapshot yet: released
    nxrt::services::modapi::input_snapshot_key(62, true);
    CHECK_EQ(t->key_down(62), 1);
    nxrt::services::modapi::input_snapshot_key(62, false);
    CHECK_EQ(t->key_down(62), 0);

    uint32_t pad_buttons = 0;
    int16_t pad_axes[6] = {};
    CHECK_EQ(t->pad(&pad_buttons, pad_axes), 0);          // no pad connected
    const int16_t axes[6] = {100, -200, 300, -400, 32767, 0};
    nxrt::services::modapi::input_snapshot_pad(0x5u, axes, true);
    CHECK_EQ(t->pad(&pad_buttons, pad_axes), 1);
    CHECK_EQ(pad_buttons, 0x5u);
    CHECK_EQ(pad_axes[4], 32767);
    nxrt::services::modapi::input_snapshot_clear();
    CHECK_EQ(t->pad(&pad_buttons, pad_axes), 0);
    CHECK_EQ(t->key_down(62), 0);

    CHECK_EQ(t->hold("mod.table"), 1);
    CHECK(nxp::input_captured());
    CHECK_EQ(t->hold("mod.other"), 0);
    t->release("mod.table");
    CHECK(!nxp::input_captured());
}

NXTEST(input_reaches_the_player_input_gate) {
    // The registry is what a v6 host answers through get_interface.
    const void* table = interfaces().find(nxp::kInputName, nxp::kVersion, nullptr);
    REQUIRE(table != nullptr);
    const auto* t = static_cast<const nxp::InputTable*>(table);
    CHECK_EQ(t->hold("mod.registry"), 1);
    CHECK(nxp::input_captured());
    t->release("mod.registry");
    CHECK(!nxp::input_captured());
    CHECK(interfaces().find(nxp::kInputName, 2, nullptr) == nullptr);   // no v2
}

NXTEST(capture_paths_are_validated) {
    CHECK(nxp::capture_valid_path("shot.png"));
    CHECK(nxp::capture_valid_path("C:/Games/EmblemWeave/shots/Trinity.PNG"));
    CHECK(!nxp::capture_valid_path(nullptr));
    CHECK(!nxp::capture_valid_path(""));
    CHECK(!nxp::capture_valid_path("shot.jpg"));
    CHECK(!nxp::capture_valid_path("../shot.png"));
    CHECK(!nxp::capture_valid_path("shots/../../shot.png"));
    CHECK(!nxp::capture_valid_path("shot\n.png"));
}

NXTEST(capture_is_absent_until_a_renderer_is_bound) {
    nxp::capture_reset_for_tests();
    CHECK(nxp::capture_table() == nullptr);
    CHECK(interfaces().find(nxp::kCaptureName, nxp::kVersion, nullptr) == nullptr);
    CHECK_EQ(nxp::capture_request("shot.png"), 0u);   // no id when it cannot be served
}

NXTEST(capture_requests_are_serialized_and_reported) {
    nxp::capture_reset_for_tests();
    FakeSink sink;
    nxp::capture_bind([&sink](const std::string& path, nxp::CaptureDone done) { return sink(path, std::move(done)); });
    const nxp::CaptureTable* t = nxp::capture_table();
    REQUIRE(t != nullptr);
    CHECK_EQ(t->size, sizeof(nxp::CaptureTable));
    REQUIRE(interfaces().find(nxp::kCaptureName, nxp::kVersion, nullptr) != nullptr);

    const uint32_t first = t->request_png("shots/first.png");
    REQUIRE(first != 0);
    CHECK_EQ(sink.paths.size(), 1u);                      // dispatched
    CHECK_EQ(t->status(first), nxp::kCapturePending);

    const uint32_t second = t->request_png("shots/second.png");
    REQUIRE(second != 0 && second != first);
    CHECK_EQ(sink.paths.size(), 1u);                      // waits behind the first
    CHECK_EQ(t->status(second), nxp::kCapturePending);

    sink.dones[0](true);
    CHECK_EQ(t->status(first), nxp::kCaptureWritten);
    CHECK_EQ(sink.paths.size(), 2u);                      // the second started
    CHECK_EQ(sink.paths[1], std::string("shots/second.png"));

    sink.dones[1](false);
    CHECK_EQ(t->status(second), nxp::kCaptureFailed);
    CHECK(!nxp::capture_error(second).empty());

    const uint32_t third = t->request_png("shots/third.png");
    REQUIRE(third != 0);
    CHECK_EQ(sink.paths.size(), 3u);
    nxp::capture_unbind();                                // shutdown fails what is still pending
    CHECK_EQ(t->status(third), nxp::kCaptureFailed);
    CHECK(nxp::capture_table() == nullptr);

    nxp::capture_reset_for_tests();
}

NXTEST(capture_completion_is_reported_once) {
    // The done callback is the writer's; a second report for the same id (a
    // resumed or duplicated callback) must not rewrite the result or move the
    // queue on twice.
    nxp::capture_reset_for_tests();
    FakeSink sink;
    nxp::capture_bind([&sink](const std::string& path, nxp::CaptureDone done) { return sink(path, std::move(done)); });
    const nxp::CaptureTable* t = nxp::capture_table();
    REQUIRE(t != nullptr);

    const uint32_t id = t->request_png("shots/once.png");
    REQUIRE(id != 0);
    REQUIRE(sink.dones.size() == 1u);
    sink.dones[0](true);
    CHECK_EQ(t->status(id), nxp::kCaptureWritten);
    CHECK(nxp::capture_error(id).empty());

    sink.dones[0](false);                                 // a late failure report
    CHECK_EQ(t->status(id), nxp::kCaptureWritten);        // a written request never turns into a failure
    CHECK(nxp::capture_error(id).empty());

    const uint32_t next = t->request_png("shots/next.png");
    REQUIRE(next != 0);
    CHECK_EQ(sink.paths.size(), 2u);                      // the queue advanced once, not twice

    nxp::capture_unbind();
    nxp::capture_reset_for_tests();
}

NXTEST(capture_unbind_fails_the_requests_that_are_only_waiting) {
    // Play mode stopping (or the renderer going away) has to resolve the request
    // in the renderer and the ones still queued behind it, and stop answering.
    nxp::capture_reset_for_tests();
    FakeSink sink;
    nxp::capture_bind([&sink](const std::string& path, nxp::CaptureDone done) { return sink(path, std::move(done)); });
    const nxp::CaptureTable* t = nxp::capture_table();
    REQUIRE(t != nullptr);

    const uint32_t running = t->request_png("shots/running.png");
    const uint32_t waiting = t->request_png("shots/waiting.png");
    REQUIRE(running != 0 && waiting != 0);
    REQUIRE(sink.paths.size() == 1u);                     // one in the renderer, one queued
    CHECK_EQ(t->status(waiting), nxp::kCapturePending);

    nxp::capture_unbind();
    CHECK_EQ(t->status(running), nxp::kCaptureFailed);
    CHECK_EQ(t->status(waiting), nxp::kCaptureFailed);
    CHECK(!nxp::capture_error(waiting).empty());
    CHECK(nxp::capture_table() == nullptr);
    CHECK_EQ(t->request_png("shots/after.png"), 0u);      // nothing can serve it any more

    nxp::capture_reset_for_tests();
}

// nxp.render: the host owns the pass and the parameters reach the renderer's
// existing grade. What it cannot serve it refuses, and a refusal changes nothing.
NXTEST(render_grade_is_host_owned_and_rejects_what_it_cannot_serve) {
    nxp::render_reset_for_tests();
    nxp::render_clear_grade();
    const nxp::RenderTable* t = nxp::render_table();
    REQUIRE(t != nullptr);
    CHECK_EQ(t->size, nxp::kRenderSize);
    CHECK_EQ(t->version, 1u);

    // Only the picture controls are served here; no scene grade, depth or depth of field pass is offered to a plugin.
    CHECK((t->capabilities() & nxp::kRenderCapGrade) == 0);   // no scene grade in this runtime
    CHECK((t->capabilities() & nxp::kRenderCapPicture) != 0);
    CHECK((t->capabilities() & nxp::kRenderCapDepthOfField) == 0);
    CHECK_EQ(t->frame_info(nullptr), 0);   // no renderer bound: no frame to describe

    nxp::RenderGrade g{};
    g.size = nxp::kRenderGradeSize;
    g.version = 1;
    g.contrast = 1.1f;
    g.saturation = 1.2f;
    g.shadows = 1.0f;
    g.highlights = 1.0f;
    g.gamma = 1.05f;
    g.black = -0.02f;
    g.enabled = 1;
    CHECK_EQ(t->set_grade(&g), 1);
    CHECK(std::fabs(nxrt::extras::picture_live().contrast - 1.1f) < 1e-6f);
    CHECK(std::fabs(nxrt::extras::picture_live().saturation - 1.2f) < 1e-6f);

    // One value out of range rejects the whole call; the applied grade stays.
    g.contrast = 3.0f;
    CHECK_EQ(t->set_grade(&g), 0);
    CHECK(std::fabs(nxrt::extras::picture_live().contrast - 1.1f) < 1e-6f);

    // The original, shorter layout is still accepted (append-only rule).
    nxp::RenderGrade older{};
    older.size = nxp::kRenderGradeShortSize;
    older.version = 1;
    older.contrast = 1.0f;
    older.saturation = 1.0f;
    older.shadows = 1.0f;
    older.highlights = 1.0f;
    CHECK_EQ(t->set_grade(&older), 1);

    // A null grade, a shorter-than-original struct and a future version are refused.
    CHECK_EQ(t->set_grade(nullptr), 0);
    older.size = nxp::kRenderGradeShortSize - 4;
    CHECK_EQ(t->set_grade(&older), 0);
    older.size = nxp::kRenderGradeShortSize;
    older.version = 2;
    CHECK_EQ(t->set_grade(&older), 0);

    // enabled = 0 keeps the call valid but leaves the frame untouched.
    older.version = 1;
    older.enabled = 0;
    CHECK_EQ(t->set_grade(&older), 1);
    CHECK(std::fabs(nxrt::extras::picture_live().saturation - 1.0f) < 1e-6f);

    nxp::render_clear_grade();
    CHECK(std::fabs(nxrt::extras::picture_live().contrast - 1.0f) < 1e-6f);
    nxp::render_reset_for_tests();
}

// nxp.render must not change the player's own picture settings: while a mod's
// grade is active it replaces the four colour controls in the live picture, the
// player's colour-blind filter stays, and clearing the grade gives the player's
// controls back.
NXTEST(render_grade_preserves_live_picture_and_effects) {
    nxp::render_reset_for_tests();
    nxp::render_clear_grade();
    const nxrt::extras::Settings saved_settings = nxrt::extras::settings();

    nxrt::extras::PictureSettings pic{};
    pic.contrast = 1.25;
    pic.saturation = 1.3;
    pic.colour_blind = 2;
    nxrt::extras::set_picture_live(pic);
    const nxrt::extras::PictureLive before = nxrt::extras::picture_live();
    REQUIRE(before.active);
    CHECK(std::fabs(before.contrast - 1.25f) < 1e-5f);

    nxp::RenderGrade g{};
    g.size = nxp::kRenderGradeSize;
    g.version = 1;
    g.contrast = 1.1f;
    g.saturation = 1.2f;
    g.shadows = 1.0f;
    g.highlights = 1.0f;
    g.gamma = 1.05f;
    g.black = -0.02f;
    g.enabled = 1;
    CHECK_EQ(nxp::render_set_grade(&g), 1);
    const nxrt::extras::PictureLive during = nxrt::extras::picture_live();
    REQUIRE(during.active);
    CHECK(std::fabs(during.contrast - 1.1f) < 1e-6f);
    CHECK(std::fabs(during.saturation - 1.2f) < 1e-6f);
    CHECK(std::fabs(during.black + 0.02f) < 1e-6f);
    CHECK(std::fabs(during.gamma - 1.05f) < 1e-6f);
    CHECK_EQ(during.colour_blind, 2);   // the player's filter stays

    nxp::render_clear_grade();
    const nxrt::extras::PictureLive cleared = nxrt::extras::picture_live();
    REQUIRE(cleared.active);
    CHECK(std::fabs(cleared.contrast - 1.25f) < 1e-5f);
    CHECK(std::fabs(cleared.saturation - 1.3f) < 1e-5f);
    CHECK_EQ(cleared.colour_blind, 2);

    // Exposure, shadows and highlights have no pass here: the contract makes set_grade answer 0 for them, and nothing changes.
    nxrt::extras::set_picture_live(nxrt::extras::PictureSettings{});
    nxp::RenderGrade scene = g;
    scene.exposure = 0.5f;
    CHECK_EQ(nxp::render_set_grade(&scene), 0);
    scene.exposure = 0.0f;
    scene.shadows = 1.2f;
    CHECK_EQ(nxp::render_set_grade(&scene), 0);
    CHECK(!nxrt::extras::picture_live().active);

    // A near-neutral value from float maths still counts as neutral.
    scene.shadows = 1.00001f;
    CHECK_EQ(nxp::render_set_grade(&scene), 1);
    nxp::render_clear_grade();
    CHECK(!nxrt::extras::picture_live().active);

    // With neutral player controls and no mod grade, the picture step stays off.
    nxrt::extras::set_picture_live(nxrt::extras::PictureSettings{});
    CHECK(!nxrt::extras::picture_live().active);

    nxrt::extras::set_settings(saved_settings);
    nxp::render_reset_for_tests();
}

// A bound listener is handed every accepted grade (kept from EmblemWeave; this
// runtime binds none, the picture pass reads extras::picture_live()).
NXTEST(render_grade_reaches_a_bound_sink) {
    nxp::render_reset_for_tests();
    struct Seen {
        int calls = 0;
        bool active = false;
        float contrast = 0, saturation = 0, gamma = 0, black = 0;
    } seen;
    nxp::render_bind([&seen](bool active, const nxp::RenderGrade& g) {
        ++seen.calls;
        seen.active = active;
        seen.contrast = g.contrast;
        seen.saturation = g.saturation;
        seen.gamma = g.gamma;
        seen.black = g.black;
    });
    CHECK_EQ(seen.calls, 1);   // binding pushes the current grade, which is neutral
    CHECK(!seen.active);
    CHECK(std::fabs(seen.saturation - 1.0f) < 1e-6);

    nxp::RenderGrade g{};
    g.size = nxp::kRenderGradeSize;
    g.version = 1;
    g.contrast = 1.2f;
    g.saturation = 0.0f;
    g.shadows = 1.0f;
    g.highlights = 1.0f;
    g.gamma = 1.1f;
    g.black = 0.05f;
    g.enabled = 1;
    CHECK_EQ(nxp::render_set_grade(&g), 1);
    CHECK_EQ(seen.calls, 2);
    CHECK(seen.active);
    CHECK(std::fabs(seen.saturation) < 1e-6);
    CHECK(std::fabs(seen.contrast - 1.2f) < 1e-6);
    CHECK(std::fabs(seen.gamma - 1.1f) < 1e-6);
    CHECK(std::fabs(seen.black - 0.05f) < 1e-6);

    nxp::render_clear_grade();
    CHECK_EQ(seen.calls, 3);
    CHECK(!seen.active);
    nxp::render_reset_for_tests();
}

// nxp.host: Trinity's NXP_INTERFACE_HOST. The launcher's interface documentation listed this name among the ones a code mod
// can ask for, but nothing registered it, so get_interface answered NULL for a name the shared contract says is available.
// A mod could not tell which host it was running in (EmblemWeave, fefw-recomp, ObeliskChamber) except by guessing.
NXTEST(host_info_is_served_and_describes_this_runtime) {
    const void* raw = get_interface(nullptr, nxp::kHostName, 1);
    REQUIRE(raw != nullptr);
    const nxp::HostInfo* h = static_cast<const nxp::HostInfo*>(raw);
    // The profile names a language, so the long table is published with Trinity's canonical tag and its capability bit:
    // the runtime's own codes ("en-US", "ja") are the settings services' 8-byte strings, not BCP-47, which is why the tag
    // comes from a mapping and not from those codes.
    const char* want = nxp::language_tag(static_cast<uint32_t>(nxrt::services::profile().language));
    REQUIRE(want != nullptr);
    CHECK_EQ(h->size, nxp::kHostInfoSize);
    CHECK_EQ(std::string(h->game_language ? h->game_language : ""), std::string(want));
    CHECK(h->game_language != nullptr && h->game_language[0] != '\0');
    CHECK_EQ(h->version, 1u);
    CHECK_EQ(h->api_version, NXMOD_API_VERSION);
    CHECK_EQ(h->abi_version, 1u);
    // The identity Trinity's catalog uses for this runtime, unless a build overrides it.
#ifdef NXRT_HOST_ID
    CHECK_EQ(std::string(h->host_id ? h->host_id : ""), std::string(NXRT_HOST_ID));
#else
    CHECK_EQ(std::string(h->host_id ? h->host_id : ""), std::string("obelisk-chamber"));
#endif
#ifdef NXRT_HOST_NAME
    CHECK_EQ(std::string(h->host_name ? h->host_name : ""), std::string(NXRT_HOST_NAME));
#else
    CHECK_EQ(std::string(h->host_name ? h->host_name : ""), std::string("ObeliskChamber"));
#endif
    CHECK(h->host_id != nullptr && h->host_name != nullptr);
    CHECK(h->host_version != nullptr);
    // The build identity: NXRT_BUILD_COMMIT when a build defines it, else an empty string, never a made-up one.
#ifdef NXRT_BUILD_COMMIT
    CHECK_EQ(std::string(h->host_version ? h->host_version : ""), std::string(NXRT_BUILD_COMMIT));
    CHECK(h->host_version != nullptr && h->host_version[0] != '\0');
#else
    CHECK_EQ(std::string(h->host_version ? h->host_version : ""), std::string(""));
#endif
    CHECK((h->capabilities & nxp::kCapHostInfo) != 0);
    CHECK((h->capabilities & nxp::kCapNxmod) != 0);
    CHECK((h->capabilities & nxp::kCapInput) != 0);
    CHECK((h->capabilities & nxp::kCapCapture) != 0);
    CHECK((h->capabilities & nxp::kCapRender) != 0);
    CHECK((h->capabilities & nxp::kCapNotice) != 0);
    CHECK((h->capabilities & nxp::kCapGraphics) != 0);
    // Advertised only when the runtime answers for it: nxp.ui (portable widgets), nxp.settings and nxp.files are not served.
    CHECK((h->capabilities & nxp::kCapUiWidgets) == 0);
    CHECK((h->capabilities & nxp::kCapSettings) == 0);
    CHECK((h->capabilities & nxp::kCapFiles) == 0);
    CHECK((h->capabilities & nxp::kCapGameLanguage) != 0);

    // A version the runtime does not have is NULL, version 0 asks for any, and the answer is the same table every time.
    CHECK(get_interface(nullptr, nxp::kHostName, 2) == nullptr);
    CHECK(get_interface(nullptr, nxp::kHostName, 0) == raw);
    CHECK(get_interface(nullptr, nxp::kHostName, 1) == raw);
}

// Every nn::settings Language value maps to Trinity's canonical BCP-47 tag (NXP_LANGUAGE_*), and nothing outside the enum
// gets a made-up one. The mapping is what nxp.host publishes, so a plugin comparing tags case-insensitively sees the
// spelling the contract lists, not the runtime's own settings codes.
// nxp.graphics: read-only state and frame timing. It reports what the live
// settings say, refuses malformed buffers, and never advertises depth, motion
// vectors, profiles or GPU metrics this runtime cannot answer.
NXTEST(graphics_info_reports_live_state_and_frame_extent) {
    nxp::graphics_reset_for_tests();
    const nxp::GraphicsTable* t = nxp::graphics_table();
    REQUIRE(t != nullptr);
    CHECK_EQ(t->size, nxp::kGraphicsSize);
    CHECK_EQ(t->version, 1u);
    const uint32_t caps = t->capabilities();
    CHECK((caps & nxp::kGraphicsCapPostfx) != 0);
    CHECK((caps & nxp::kGraphicsCapHdr) != 0);
    CHECK((caps & nxp::kGraphicsCapDiagnostics) != 0);
    CHECK((caps & nxp::kGraphicsCapFrameStats) != 0);
    CHECK((caps & nxp::kGraphicsCapDepthInfo) == 0);
    CHECK((caps & nxp::kGraphicsCapMotionVectors) == 0);
    CHECK((caps & nxp::kGraphicsCapProfiles) == 0);
    CHECK((caps & nxp::kGraphicsCapGpuMetrics) == 0);

    nxp::GraphicsInfo bad{};
    bad.size = nxp::kGraphicsInfoSize - 4;
    bad.version = 1;
    CHECK_EQ(t->info(&bad), 0);
    CHECK_EQ(t->info(nullptr), 0);
    bad.size = nxp::kGraphicsInfoSize;
    bad.version = 2;
    CHECK_EQ(t->info(&bad), 0);

    nxp::GraphicsInfo info{};
    info.size = nxp::kGraphicsInfoSize;
    info.version = 1;
    CHECK_EQ(t->info(&info), 1);
    CHECK_EQ(info.capabilities, caps);
    CHECK_EQ(std::string(info.renderer), std::string("none"));   // no renderer bound yet
    CHECK_EQ(info.width, 0u);
    CHECK_EQ(info.depth_format, nxp::kGraphicsDepthUnknown);

    // A bound frame supplies the extent and output kind without exposing a handle.
    nxp::graphics_bind([] {
        nxp::GraphicsFrame f{};
        f.width = 1920;
        f.height = 1080;
        f.output = nxp::kGraphicsOutputHdr10;
        f.known = true;
        return f;
    });
    CHECK_EQ(t->info(&info), 1);
    CHECK_EQ(info.width, 1920u);
    CHECK_EQ(info.height, 1080u);
    CHECK_EQ(info.output, nxp::kGraphicsOutputHdr10);
    CHECK_EQ(std::string(info.renderer), std::string("vulkan"));
    nxp::graphics_reset_for_tests();

    // Live picture settings drive the active flags and effect name; frame generation comes from the backend's last report.
    const nxrt::extras::Settings saved = nxrt::extras::settings();
    nxrt::extras::Settings s = saved;
    s.picture.contrast = 1.0;
    s.picture.saturation = 1.0;
    s.picture.black = 0.0;
    s.picture.gamma = 1.0;
    s.picture.colour_blind = 1;
    nxrt::extras::set_settings(s);
    nxrt::render_status::set_framegen(nxrt::render_status::FrameGen::Generating, false, true, nxrt::render_status::Pause::None, 0, 0, 0,
                                      0.0, 0.0);
    CHECK_EQ(t->info(&info), 1);
    CHECK_EQ(std::string(info.postfx_effect), std::string("colour-blind"));
    CHECK((info.flags & nxp::kGraphicsFlagPostfxActive) != 0);
    CHECK((info.flags & nxp::kGraphicsFlagEffectActive) != 0);
    CHECK((info.flags & nxp::kGraphicsFlagFramegenActive) != 0);
    CHECK_EQ(std::string(info.frame_generation), std::string("fsr3"));
    nxrt::render_status::set_framegen(nxrt::render_status::FrameGen::Off, false, false, nxrt::render_status::Pause::None, 0, 0, 0, 0.0,
                                      0.0);
    nxrt::extras::set_settings(saved);
    CHECK_EQ(t->info(&info), 1);
    CHECK((info.flags & nxp::kGraphicsFlagFramegenActive) == 0);
    CHECK_EQ(std::string(info.frame_generation), std::string("off"));

    nxp::GraphicsStats stats{};
    stats.size = nxp::kGraphicsStatsSize;
    stats.version = 1;
    CHECK_EQ(t->stats(&stats), 1);
    CHECK_EQ(stats.size, nxp::kGraphicsStatsSize);
    CHECK_EQ(stats.gpu_ms, 0.0);
    CHECK_EQ(t->stats(nullptr), 0);
    stats.size = nxp::kGraphicsStatsSize - 4;
    CHECK_EQ(t->stats(&stats), 0);

    CHECK(get_interface(nullptr, nxp::kGraphicsName, 1) == t);
    CHECK(get_interface(nullptr, nxp::kGraphicsName, 2) == nullptr);
    nxp::graphics_reset_for_tests();
}

NXTEST(host_language_tags_are_trinitys_canonical_tags) {
    struct Row {
        uint32_t language;
        const char* tag;
    };
    const Row rows[] = {
        {0, "ja-JP"},    {1, "en-US"},  {2, "fr-FR"},   {3, "de-DE"},    {4, "it-IT"},     {5, "es-ES"},
        {6, "zh-CN"},    {7, "ko-KR"},  {8, "nl-NL"},   {9, "pt-PT"},    {10, "ru-RU"},    {11, "zh-TW"},
        {12, "en-GB"},   {13, "fr-CA"}, {14, "es-419"}, {15, "zh-Hans"}, {16, "zh-Hant"},  {17, "pt-BR"},
    };
    for (const Row& r : rows) {
        const char* got = nxp::language_tag(r.language);
        REQUIRE(got != nullptr);
        CHECK_EQ(std::string(got), std::string(r.tag));
    }
    CHECK_EQ(nxp::language_tag(18), nullptr);   // Language::Count
    CHECK_EQ(nxp::language_tag(99), nullptr);
}
