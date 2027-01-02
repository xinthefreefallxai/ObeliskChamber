// SPDX-License-Identifier: GPL-3.0-or-later
// nvnQueuePresentTexture: the window texture is drawn into the Renderer's frame (swapchain or headless image) and presented.
// The shell's FrameLimiter, when given, paces the frame (begin_frame before the image is acquired).
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <memory>
#include <vector>

#include "nxrt/boot_timeline.h"
#include "nxrt/config.h"
#include "nxrt/diag.h"
#include "nxrt/extras.h"
#include "nxrt/game.h"
#include "nxrt/lowlat.h"
#include "extras/output_pass.h"
#include "extras/framegen.h"
#include "nvn_framegen.h"
#include "nxrt/frame_limiter.h"
#include "nxrt/gauge.h"
#include "nxrt/gfx_tuning.h"
#include "nxrt/ftrace.h"
#include "nxrt/log.h"
#include "nxrt/own_scene.h"
#include "nxrt/platform.h"
#include "nxrt/render_status.h"
#include "nvn_gpu_internal.h"
#include "nvn_own.h"
#include "own/own_mark.h"
#include "submit_timeline.h"

namespace nxrt::nvn::be::gpu {

namespace {
struct CaptureEnd {
    ~CaptureEnd() {
        trace_dump_targets();
    }
};

// [nvn] shot_frames = "300,1000:2000:50" (NXRT_NVN_SHOT_FRAMES): the presented frames (counted from 1 like the trace) whose picture is written as
// <shot_dir>/<number, 6 digits>.png (default shot_dir "shots"). A range is from:to:step. Lets a run be compared frame by frame against a reference capture.
struct ShotSpec { int64_t from, to, step; };
std::vector<ShotSpec> g_shots;
bool g_shots_read = false;
std::string g_shot_dir;

void read_shots() {
    g_shots_read = true;
    g_shot_dir = nxrt::config_get_str("nvn", "shot_dir", "shots");
    const std::string spec = nxrt::config_get_str("nvn", "shot_frames", "");
    size_t i = 0;
    while (i < spec.size()) {
        size_t j = spec.find(',', i);
        if (j == std::string::npos) j = spec.size();
        const std::string item = spec.substr(i, j - i);
        long long a = 0, b = 0, c = 1;
        const int n = std::sscanf(item.c_str(), "%lld:%lld:%lld", &a, &b, &c);
        if (n == 1) g_shots.push_back({a, a, 1});
        else if (n >= 2 && c > 0) g_shots.push_back({a, b, c});
        i = j + 1;
    }
}

bool shot_wanted(int64_t n) {
    if (!g_shots_read) read_shots();
    for (const ShotSpec& s : g_shots)
        if (n >= s.from && n <= s.to && (n - s.from) % s.step == 0) return true;
    return false;
}

// The console's display paces a game that steps its logic by a fixed amount per frame: nvnWindowSetPresentInterval(n) shows each frame
// for at least n refreshes of its 60 Hz display. [nvn] present_interval_hz (default: the title's game::Info::present_interval_hz, 0 = off)
// gives the frame limiter that rate / n as the game's rate, independent of the host display's refresh rate and of vsync. Interval 0
// (present at once) sets no rate.
double game_rate(Window* w) {
    static const double cfg_hz = nxrt::config_get_double("nvn", "present_interval_hz", static_cast<double>(nxrt::game::info().present_interval_hz));
    if (!(cfg_hz > 0)) return 0;
    const double set_hz = nxrt::present_interval_hz_override();
    const double hz = set_hz > 0 ? set_hz : cfg_hz;
    int n;
    {
        std::lock_guard<std::mutex> lk(w->lock);
        n = w->present_interval;
    }
    static int logged = -1;
    static double logged_hz = 0;
    if (n != logged || hz != logged_hz) {
        logged = n;
        logged_hz = hz;
        NXLOG_I("nvn", "present interval %d: the game's frame rate is %.2f fps", n, n > 0 ? hz / n : 0.0);
    }
    return n > 0 ? hz / n : 0;
}

// [nvn] frame_csv = <file> (default empty: off): one line per present for frame pacing analysis: the present's number, the time the
// frame left the limiter and the time its present call returned (ms since the first line), the limiter's wait (ms), the game's rate (fps).
struct FrameCsv {
    FILE* f = nullptr;
    uint64_t t0 = 0;
    bool tried = false;
};
FrameCsv g_csv;

void frame_csv_line(int64_t n, uint64_t start_ns, uint64_t end_ns, uint64_t wait_ns, double game_fps, uint64_t present_call_ns, uint64_t sleep_ns) {
    if (!g_csv.tried) {
        g_csv.tried = true;
        const std::string path = nxrt::config_get_str("nvn", "frame_csv", "");
        if (!path.empty() && (g_csv.f = std::fopen(path.c_str(), "w"))) {
            std::fprintf(g_csv.f, "present,start_ms,end_ms,wait_ms,game_fps,present_call_ms,reflex_sleep_ms\n");
            NXLOG_I("nvn", "frame csv %s: its time 0 is the time of this line", path.c_str());
        }
        g_csv.t0 = start_ns;
    }
    if (!g_csv.f) return;
    std::fprintf(g_csv.f, "%lld,%.3f,%.3f,%.3f,%.2f,%.3f,%.3f\n", static_cast<long long>(n), static_cast<double>(start_ns - g_csv.t0) * 1e-6,
                 static_cast<double>(end_ns - g_csv.t0) * 1e-6, static_cast<double>(wait_ns) * 1e-6, game_fps,
                 static_cast<double>(present_call_ns) * 1e-6, static_cast<double>(sleep_ns) * 1e-6);
    if ((n & 255) == 0) std::fflush(g_csv.f);
}

}  // namespace

void present_on_render_thread(Window* w, int index, bool again, uint32_t frame) {
    NXFT("present");
    const uint64_t tl_enter = gfx::timeline::recording() ? gfx::timeline::cpu_now() : 0;   // [prof] submit_timeline
    nxrt::HitchTimer ht_present(nxrt::kHpRenderPresent);
    CaptureEnd capture_end;
    // A frame that never reaches the screen must not lend its upscaler to the next one, or its Native depth and motion to frame generation.
    struct Skipped {
        bool now, native;
        ~Skipped() {
            if (!now) return;
            render_status::skip_screen();
            if (!native) return;
            extras::framegen_present_skipped({current_serial, proven_completed});
            fg_hudless_skipped();
        }
    } skipped{!again, own::enabled()};  // one shown again is not the frame that is being made
    replay_frame_presented(again, frame);   // the frame's [hdr] ui_nits verdict, before the output pass and the overlay read it
    if (!again) gpu::dynres_host_present();   // [nvn] dynres_host: the frame window for telling scene targets from output ones ends here
    gfx::Renderer* rend = renderer();
    PresentPass* pp = present_pass();
    if (!w || index < 0 || static_cast<size_t>(index) >= w->textures.size()) return;
    Texture* t = w->textures[index].get();
    if (!t) return;
    const bool alone = !again && own_alone(), marked = !again && own::marking(), ours = marked && alone;   // before the count goes on
    // For the loading rule (note_frame_for_pacing). Asked as late as it goes: the commands of our picture may be thrown away until then.
    const auto note_new_scene = [&] {
        if (alone && own::shown_in(frame) == own::Shown::Ours) own_presented_new(counters().presents.load(std::memory_order_relaxed));
    };
    if (!again) {
        const uint64_t n = counters().presents.fetch_add(1, std::memory_order_relaxed) + 1;
        boot_first_frame();
        gfx::timeline::on_present(n);   // [prof] submit_timeline: the window's start and end
    }
    // the freeze watchdog counts presented frames (and the test runner its frames); a frame shown again while the game waits on the player counts too
    { NXFT("present.frame_tick"); diag_frame_tick(); }
    gfx::Renderer::SubmitPrefix pre;
    if (skipped.native && !own_cover_may_present(frame, again, alone, pre.require_picture)) return;
    if (!rend || !pp) return;
    { NXFT("present.tex"); if (!tex_gpu(t)) return; }
    // Both Fortune's Weave builds use RGB10A2 for graphics modes 2/4/6 and RGBA8_SRGB otherwise.
    // A queued present (or a repeat of it) can still have the old window after the VI change.
    const bool game_window = game::info().vi_hdr_status_sdr;
    if (game_window) extras::hdr_note_native_frame(t->b.format == NVN_FORMAT_RGB10A2);
    extras::pace_note_present();
    uint64_t frame_wait = 0;
    double frame_rate = 0;
    if (FrameLimiter* lim = limiter()) {
        frame_rate = game_rate(w);
        if (extras::framegen_requested()) {   // with vsync, frame generation's two presents per frame must fit the display (framegen.h)
            static float hz = 0;
            static uint64_t hz_at = 0;
            const uint64_t now = FrameLimiter::now_ns();
            if (!hz_at || now - hz_at > 1000000000ull) {
                // [dlss] frame_gen_test_refresh_hz: test aid, the refresh rate the pacing rule assumes (the display itself is unchanged)
                static const double test_hz = nxrt::config_get_double("dlss", "frame_gen_test_refresh_hz", 0.0);
                hz = test_hz > 0 ? static_cast<float>(test_hz) : platform::display_refresh_hz();
                hz_at = now;
            }
            frame_rate = extras::framegen_pace(frame_rate, rend->present_mode() == gfx::PresentMode::Fifo, hz);
        }
        lim->set_game_fps(frame_rate);
        // the pre-frame hook (present mode changes) always runs here; the wait runs here only when no frame boundary has paced this present (S18)
        { NXFT("present.hook"); lim->run_pre_frame_hook(); }
        if (!(extras::pace_in_main() && extras::pace_boundary_consume())) {
            NXFT("limiter");
            nxrt::HitchTimer ht(nxrt::kHpRenderLimiter);
            lim->begin_frame_nohook();
            frame_wait = lim->last_wait_ns();
        }
    }
    const uint64_t frame_start = FrameLimiter::now_ns();
    const uint64_t tl_limited = tl_enter ? gfx::timeline::cpu_now() : 0;
    if (!again) {
        const int64_t n = static_cast<int64_t>(counters().presents.load());
        if (shot_wanted(n)) {
            char name[64];
            std::snprintf(name, sizeof name, "/%06lld.png", static_cast<long long>(n));
            rend->request_screenshot(g_shot_dir + name);
        }
    }
    gfx::FrameInfo fi;
    { NXFT("present.acquire"); nxrt::HitchTimer ht(nxrt::kHpRenderAcquire); if (!rend->begin_frame(&fi)) return note_new_scene(); }   // minimised: nobody sees it, but the scene is there
    if (marked) own::mark_present(*rend, {ours, own::shown_in(frame)});   // only now: a picture that is asked for waits for the next frame that begins
    if (tl_enter) gfx::timeline::present_begin(counters().presents.load(std::memory_order_relaxed), tl_enter, tl_limited, gfx::timeline::cpu_now());
    skipped.now = false;
    ft::frame();
    Frame f;
    f.cb = fi.cmd;
    f.serial = current_serial();
    VkImageView src = VK_NULL_HANDLE;
    {
        NXFT("present.transition");
        tex_settle_layouts(false);      // what the submissions before it changed stays, whatever becomes of the present's
        tex_transition(t, f, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        src = tex_present_view(t);
    }
    if (extras::hdr_game_pq()) {
        // Native HDR: the format the game presents its own HDR picture in, once per change (PQ in 10-bit UNORM is expected; 8-bit would band)
        static VkFormat s_logged = VK_FORMAT_UNDEFINED;
        if (const VkFormat vf = tex_vk_format(t); vf != s_logged) {
            s_logged = vf;
            const VkExtent3D le = tex_image_extent(t, 0);
            NXLOG_I("nvn", "HDR native: the game presents a %ux%u texture, VkFormat %d", le.width, le.height, static_cast<int>(vf));
        }
    }
    NXFT("present.record");
    const VkExtent3D e = tex_image_extent(t, 0);     // a scaled target is presented whole (its crop in image texels)
    int32_t crop[4] = {w->crop[0], w->crop[1], w->crop[2], w->crop[3]};
    if (const float sc = tex_scale(t); sc != 1.0f)
        for (int32_t& c : crop) c = static_cast<int32_t>(std::lround(static_cast<float>(c) * sc));
    pp->set_flip_y(window_origin_mode() == NVN_WINDOW_ORIGIN_MODE_LOWER_LEFT);   // the game runs with the lower-left origin (mode 0)
    // HDR scene / HDR swapchain / FSR 1 or NIS / picture controls go through the output pass (S14); everything else is the plain present pass of the SDR path
    const extras::HdrState hs = extras::hdr_state();
    // Snapshot once for the picture and frame generation's HUD-less copy. SDR needs no HDR settings.
    const auto hdr = hs.output != extras::OutputKind::Sdr8 ? extras::settings().hdr : extras::HdrSettings{};
    const extras::PictureLive pic = extras::picture_live();
    // Use the same rectangle for the picture, the HUD-less copy and frame generation even if a menu changes it mid-frame.
    const bool keep_aspect = gfx::tuning().keep_aspect.load(std::memory_order_relaxed);
    extras::OutputPass* op = output_pass();
    auto draw_picture = [&](VkImageView from, VkExtent2D from_extent, const int32_t* from_crop, VkImageView to) {   // also frame generation's HUD-less colour (nvn_framegen.h)
        if (op && (pp->format() != fi.format || hs.scene_hdr || hs.output != extras::OutputKind::Sdr8 || extras::upscale_mode() == extras::UpscaleMode::Fsr1 ||
                   extras::upscale_mode() == extras::UpscaleMode::Nis || pic.active)) {
            extras::OutputParams prm;
            prm.src = from;
            prm.src_extent = from_extent;
            for (int i = 0; i < 4; ++i) prm.crop[i] = from_crop[i];
            prm.keep_aspect = keep_aspect;
            prm.flip_y = window_origin_mode() == NVN_WINDOW_ORIGIN_MODE_LOWER_LEFT;
            prm.src_linear = game_window ? tex_hdr_promoted(t) : hs.scene_hdr;
            prm.src_pq = (game_window ? hs.native_frame : hs.game_pq) && hs.output != extras::OutputKind::Sdr8;
            prm.out = hs.output;
            prm.paper_white_nits = extras::hdr_output_white_nits(hs);   // the UI's white with [hdr] ui_nits, when this frame's scene got the gain
            prm.peak_nits = hs.peak_nits;
            // [hdr] sdr_gamma: the game's SDR range on a TV's power curve (HDR output only, by moistman7 in fefw-recomp, 27d07ad)
            prm.native_boost = hdr.native_highlights ? static_cast<float>(hdr.highlight_boost) : 0.0f;
            prm.sdr_gamma = static_cast<float>(hdr.sdr_gamma);
            prm.scene_gain = prm.paper_white_nits > 0 ? hs.paper_white_nits / prm.paper_white_nits : 1.0f;   // the 2.2 re-decode works on the game's own signal
            prm.fsr1 = extras::upscale_mode() == extras::UpscaleMode::Fsr1;
            prm.nis = extras::upscale_mode() == extras::UpscaleMode::Nis;
            prm.sharpness = extras::upscale_sharpness();
            prm.picture = pic.active;
            prm.pic[0] = pic.contrast;
            prm.pic[1] = pic.saturation;
            prm.pic[2] = pic.black;
            prm.pic[3] = pic.gamma;
            prm.colour_blind = pic.colour_blind;
            prm.colour_blind_strength = pic.colour_blind_strength;
            prm.tone[0] = pic.exposure;
            prm.tone[1] = pic.shadows;
            prm.tone[2] = pic.highlights;
            prm.tone[3] = pic.highlight_saturation;
            prm.dither = pic.dither;
            prm.gamut_expand = static_cast<float>(hdr.gamut_expand);
            op->record(fi.cmd, to, rend->format(), fi.extent, prm);
        } else if (pp->format() == fi.format) {
            pp->record(fi.cmd, to, fi.extent, from, from_extent, from_crop, keep_aspect);
        }
    };
    draw_picture(src, VkExtent2D{e.width, e.height}, crop, fi.view);
    submit_before_present();
    fg_hudless_present(w, t, f, fi.extent, rend->format(), again, crop, draw_picture);
    // the frame's own submissions go first: in the present's submission ([nvn] submit_batch = frame), or on their own before it
    static thread_local std::vector<VkCommandBuffer> cmds;
    const bool merged = take_batch_for_present(&cmds, &pre);
    extras::framegen_present_begin(fi.cmd, fi.extent, VkExtent2D{e.width, e.height}, crop, keep_aspect, again);
    render_status::Scene scene;
    if (!again && skipped.native) scene = own_status(frame);
    else if (const char* problem = own::start_problem()) scene.why = problem;
    render_status::set_screen(static_cast<int>(fi.extent.width), static_cast<int>(fi.extent.height), again, scene);
    const uint64_t call_start = FrameLimiter::now_ns();
    bool taken = false;
    { NXFT("present.end"); nxrt::HitchTimer ht(nxrt::kHpRenderPresentEnd); taken = rend->end_frame(merged || pre.wait || pre.require_picture ? &pre : nullptr); }
    const uint64_t call_ns = FrameLimiter::now_ns() - call_start;
    if (taken) extras::framegen_present_end({current_serial, proven_completed});
    if (merged) present_batch_done(pre);
    if (!taken) {   // it never showed what it was to show: for frame generation as a frame that was not shown
        if (!merged) tex_settle_layouts(true);     // else the drawing before it never ran either, and its half alone would leave a layout that never was
        fg_work_lost();
        extras::framegen_present_skipped({current_serial, proven_completed}, true);
    }
    if (taken && !again && skipped.native && (!pre.require_picture || pre.presented)) own_cover_presented(frame, alone);
    note_new_scene();
    if (!again) frame_csv_line(static_cast<int64_t>(counters().presents.load()), frame_start, FrameLimiter::now_ns(), frame_wait, frame_rate, call_ns, extras::framegen_take_sleep_ns());
}

}  // namespace nxrt::nvn::be::gpu
