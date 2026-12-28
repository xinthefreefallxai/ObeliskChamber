// SPDX-License-Identifier: GPL-3.0-or-later
// Tests for the Switch 2 AV1 movie decoder (media/movie_vdec.cpp): the dav1d thread hook (third_party/dav1d/src/win32/thread.c),
// frame-level parallelism settings, and the SSE2 I420 -> NV12 converter (#40).
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <set>
#include <vector>

#include "nxrt/frame_limiter.h"
#include "nxrt/movie_vdec.h"
#include "test_framework.h"

NXTEST_GROUP(media_vdec)   // outside the #if: CMake registers the group from this line whether or not dav1d is built

namespace {
void ref_i420_to_nv12(uint8_t* o, uint32_t w, uint32_t h, const uint8_t* py, ptrdiff_t sy, const uint8_t* pu, const uint8_t* pv, ptrdiff_t suv) {
    const uint32_t cw = (w + 1) / 2, ch = (h + 1) / 2;
    for (uint32_t r = 0; r < h; ++r)
        for (uint32_t x = 0; x < w; ++x) o[static_cast<size_t>(r) * w + x] = py[static_cast<ptrdiff_t>(r) * sy + x];
    uint8_t* q = o + static_cast<size_t>(w) * h;
    for (uint32_t r = 0; r < ch; ++r) {
        const uint8_t* u = pu + static_cast<ptrdiff_t>(r) * suv;
        const uint8_t* v = pv + static_cast<ptrdiff_t>(r) * suv;
        for (uint32_t x = 0; x < cw; ++x) {
            *q++ = u[x];
            *q++ = v[x];
        }
    }
}
}  // namespace

NXTEST(i420_to_nv12_matches_scalar_reference) {
    struct Case {
        uint32_t w, h;
        ptrdiff_t sy, suv;
    };
    const Case cases[] = {
        {16, 8, 16, 8},          // compact, cw < 16 (tail only)
        {32, 16, 32, 16},        // compact, cw == 16 (exact SIMD vector)
        {34, 10, 64, 32},        // strided, cw == 17 (SIMD + 1-byte tail)
        {62, 14, 128, 64},       // strided, cw == 31 (SIMD + 15-byte tail)
        {1920, 64, 1920, 960},   // 1080p-width compact
        {2560, 32, 2624, 1344},  // 1440p-width strided (dav1d padded stride)
    };
    for (const Case& tc : cases) {
        const uint32_t cw = (tc.w + 1) / 2, ch = (tc.h + 1) / 2;
        std::vector<uint8_t> y(static_cast<size_t>(tc.sy) * tc.h);
        std::vector<uint8_t> u(static_cast<size_t>(tc.suv) * ch);
        std::vector<uint8_t> v(static_cast<size_t>(tc.suv) * ch);
        for (size_t i = 0; i < y.size(); ++i) y[i] = static_cast<uint8_t>((i * 37 + 11) & 0xff);
        for (size_t i = 0; i < u.size(); ++i) u[i] = static_cast<uint8_t>((i * 53 + 7) & 0xff);
        for (size_t i = 0; i < v.size(); ++i) v[i] = static_cast<uint8_t>((i * 97 + 3) & 0xff);

        const size_t nv12_bytes = static_cast<size_t>(tc.w) * tc.h + static_cast<size_t>(cw) * 2 * ch;
        std::vector<uint8_t> got(nv12_bytes, 0xaa), want(nv12_bytes, 0x55);
        nxrt::media::i420_to_nv12(got.data(), tc.w, tc.h, y.data(), tc.sy, u.data(), v.data(), tc.suv);
        ref_i420_to_nv12(want.data(), tc.w, tc.h, y.data(), tc.sy, u.data(), v.data(), tc.suv);
        CHECK(got == want);
    }
}

namespace {
constexpr uint64_t kMs = 1'000'000;

// A light scene opens with one 120 ms frame, then draws 15 things a frame. Returns how many of the next 2 s of frames went without the limiter,
// which paces to 30 fps and otherwise lets a frame through every 1 ms (as measured at the start of a movie).
int unpaced_frames(nxrt::LoadingRule& rule, uint64_t& now, nxrt::media::MovieActivity* movie) {
    const auto present = [&](uint64_t draws) { return rule.on_present(now, draws, movie && movie->playing(static_cast<int64_t>(now))); };
    for (int i = 0; i < 90; ++i, now += 33 * kMs) present(300);   // play: far more draws
    if (movie) movie->picture(movie, static_cast<int64_t>(now));  // opened
    now += 120 * kMs;
    int n = 0;
    for (const uint64_t end = now + 2000 * kMs; now < end;) {
        const bool unpaced = present(15);
        n += unpaced;
        now += (unpaced ? 1 : 33) * kMs;
        if (movie) movie->picture(movie, static_cast<int64_t>(now));
    }
    return n;
}
}  // namespace

// The start of a movie looked like a loading screen: over 1,000 frames ran without the limiter, each a whole step for a game at 30 fps, and
// the game's clock left the movie some 40 s early.
NXTEST(a_movie_start_is_not_a_loading_screen) {
    nxrt::media::MovieActivity movie;
    nxrt::LoadingRule rule;
    uint64_t now = 1000 * kMs;
    CHECK_EQ(unpaced_frames(rule, now, &movie), 0);
}

NXTEST(loading_screens_still_run_without_the_limiter) {
    nxrt::LoadingRule rule;
    uint64_t now = 1000 * kMs;
    CHECK(unpaced_frames(rule, now, nullptr) > 1000);
    CHECK(!rule.on_present(now, 15, false));         // steady for more than 1.5 s: paced again

    // Right after a movie ended or was closed a load is as fast as ever; one the game only stopped reading holds it for 2 s at most.
    nxrt::media::MovieActivity movie;
    CHECK(!movie.playing(5));                        // none yet
    const int first = 0, second = 0;                 // two decoders
    movie.picture(&first, static_cast<int64_t>(now));
    CHECK(movie.playing(static_cast<int64_t>(now + 1999 * kMs)));
    CHECK(!movie.playing(static_cast<int64_t>(now + 2000 * kMs)));
    movie.picture(&first, static_cast<int64_t>(now));
    movie.picture(&second, static_cast<int64_t>(now));
    movie.ended(&first);                             // closed late, the next movie is already open
    CHECK(movie.playing(static_cast<int64_t>(now)));
    movie.ended(&second);
    CHECK(!movie.playing(static_cast<int64_t>(now)));
}

#if __has_include(<dav1d/dav1d.h>)
#include "../src/media/movie_av1.h"
extern "C" void (*dav1d_nxrt_thread_hook)(int begin);

namespace {
std::atomic<int> g_begins{0}, g_ends{0}, g_prio_ok{0};
std::mutex g_mu;
std::set<DWORD> g_tids;

void hook(int begin) {
    if (begin) {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
        if (GetThreadPriority(GetCurrentThread()) == THREAD_PRIORITY_ABOVE_NORMAL) g_prio_ok++;
        std::lock_guard<std::mutex> lk(g_mu);
        g_tids.insert(GetCurrentThreadId());
        g_begins++;
    } else {
        g_ends++;
    }
}
}  // namespace

NXTEST(dav1d_thread_hook_runs_on_each_task_thread) {
    g_begins = g_ends = g_prio_ok = 0;
    g_tids.clear();
    dav1d_nxrt_thread_hook = hook;
    Dav1dSettings s;
    dav1d_default_settings(&s);
    s.n_threads = 4;
    s.max_frame_delay = 0;
    CHECK(dav1d_get_frame_delay(&s) >= 2);
    Dav1dContext* c = nullptr;
    REQUIRE(dav1d_open(&c, &s) == 0);
    // dav1d_open creates its task threads (n_threads of them) but does not wait for them to run: wait here, 5 s at most
    for (int i = 0; i < 500 && g_begins.load() < 4; ++i) Sleep(10);
    const int begun = g_begins.load();
    CHECK_EQ(begun, 4);
    CHECK_EQ(g_prio_ok.load(), begun);
    {
        std::lock_guard<std::mutex> lk(g_mu);
        CHECK_EQ(static_cast<int>(g_tids.size()), begun);   // a thread of its own each time
        CHECK(g_tids.count(GetCurrentThreadId()) == 0);     // never the caller's thread
    }
    dav1d_close(&c);
    CHECK_EQ(g_ends.load(), begun);                      // dav1d_close joins them: every end ran
    dav1d_nxrt_thread_hook = nullptr;
}

NXTEST(av1_packets_after_hidden_frames_are_kept) {
    // Ten black 64x64 pictures (ffmpeg's color source, SVT-AV1, groups of four). The first packet of a group holds two hidden frames
    // and a shown one. With two frames in flight dav1d stops inside that packet, then takes its rest without giving a picture and
    // refuses the next packet once: that packet must be sent again (#462). Packets 2 and 6 were lost here.
    constexpr uint8_t kData[] = {
        0x12, 0x00, 0x0a, 0x0a, 0x00, 0x00, 0x00, 0x02, 0xaf, 0xff, 0x89, 0x5f, 0x20, 0x08, 0x32, 0x0f, 0x10, 0x00, 0xcd, 0x02,
        0x11, 0x44, 0x82, 0x02, 0x00, 0x02, 0x01, 0x8b, 0x48, 0xa4, 0x10, 0x12, 0x00, 0x32, 0x11, 0x28, 0x04, 0x00, 0x24, 0x92,
        0x49, 0x11, 0xc0, 0x04, 0x00, 0x00, 0x60, 0x00, 0x20, 0x00, 0x9c, 0x10, 0x32, 0x11, 0x28, 0x02, 0x01, 0x04, 0x92, 0x00,
        0x11, 0xc7, 0x00, 0x00, 0x01, 0x00, 0x01, 0x80, 0x00, 0x9b, 0x70, 0x32, 0x11, 0x30, 0x03, 0x00, 0x09, 0x24, 0xdb, 0x23,
        0x94, 0x00, 0x00, 0x02, 0x00, 0x03, 0x00, 0x00, 0x96, 0x40, 0x12, 0x00, 0x1a, 0x01, 0xb8, 0x12, 0x00, 0x32, 0x11, 0x30,
        0x06, 0x00, 0x0d, 0xb6, 0x00, 0x23, 0x94, 0x00, 0x00, 0x02, 0x00, 0x03, 0x00, 0x00, 0x96, 0x40, 0x12, 0x00, 0x1a, 0x01,
        0x88, 0x12, 0x00, 0x32, 0x11, 0x28, 0x08, 0x00, 0x40, 0x00, 0x00, 0x11, 0xc8, 0x04, 0x00, 0x00, 0x60, 0x00, 0x20, 0x00,
        0x96, 0xc0, 0x32, 0x11, 0x28, 0x06, 0x02, 0x00, 0x00, 0x24, 0x91, 0xca, 0x00, 0x00, 0x01, 0x00, 0x01, 0x80, 0x00, 0x96,
        0x40, 0x32, 0x11, 0x30, 0x0b, 0x00, 0x00, 0x01, 0x24, 0x23, 0x9c, 0x00, 0x00, 0x02, 0x00, 0x03, 0x00, 0x00, 0x91, 0x80,
        0x12, 0x00, 0x1a, 0x01, 0xc8, 0x12, 0x00, 0x32, 0x11, 0x30, 0x0e, 0x00, 0x12, 0x48, 0x49, 0x23, 0x9c, 0x00, 0x00, 0x02,
        0x00, 0x03, 0x00, 0x00, 0x91, 0x80, 0x12, 0x00, 0x1a, 0x01, 0x98, 0x12, 0x00, 0x32, 0x10, 0x30, 0x12, 0x04, 0x04, 0x92,
        0x49, 0x23, 0x94, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x93, 0x80,
    };
    constexpr size_t kSizes[] = {31, 59, 5, 21, 5, 59, 5, 21, 5, 20};
    constexpr int kPackets = static_cast<int>(sizeof kSizes / sizeof kSizes[0]);
    for (int delay = 1; delay <= 4; ++delay) {
        Dav1dSettings s;
        dav1d_default_settings(&s);
        s.n_threads = 4;
        s.max_frame_delay = delay;
        Dav1dContext* c = nullptr;
        REQUIRE(dav1d_open(&c, &s) == 0);
        std::vector<int64_t> times;
        auto take = [&](Dav1dPicture& p) {
            times.push_back(p.m.timestamp);
            dav1d_picture_unref(&p);
        };
        const uint8_t* next = kData;
        for (int i = 0; i < kPackets; ++i) {
            Dav1dData in{};
            uint8_t* data = dav1d_data_create(&in, kSizes[i]);
            REQUIRE(data != nullptr);
            std::memcpy(data, next, kSizes[i]);
            next += kSizes[i];
            in.m.timestamp = i;
            CHECK_EQ(nxrt::media::send_av1_packet(c, in, take), 0);
            CHECK_EQ(in.sz, 0u);
            if (in.sz) dav1d_data_unref(&in);
        }
        // The end of the stream: get the pictures still in flight.
        for (int empty = 0; empty < 2;) {
            Dav1dPicture p{};
            const int r = dav1d_get_picture(c, &p);
            if (r == 0) {
                take(p);
            } else {
                CHECK_EQ(r, DAV1D_ERR(EAGAIN));
                ++empty;
            }
        }
        dav1d_close(&c);
        CHECK_EQ(times.size(), static_cast<size_t>(kPackets));
        for (size_t i = 0; i < times.size(); ++i) CHECK_EQ(times[i], static_cast<int64_t>(i));
    }
}

NXTEST(dav1d_without_hook_still_opens) {
    dav1d_nxrt_thread_hook = nullptr;
    Dav1dSettings s;
    dav1d_default_settings(&s);
    s.n_threads = 2;
    Dav1dContext* c = nullptr;
    REQUIRE(dav1d_open(&c, &s) == 0);
    dav1d_close(&c);
    CHECK(c == nullptr);
}
#else   // built with -DNXRT_DAV1D=OFF: one skipped case, so `nxrt_tests media_vdec` still finds a test
NXTEST(dav1d_thread_hook_runs_on_each_task_thread) { nxtest::skip("built without dav1d (NXRT_DAV1D=OFF)"); }
#endif
