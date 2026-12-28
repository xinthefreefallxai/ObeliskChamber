// SPDX-License-Identifier: GPL-3.0-or-later
#include <algorithm>
#include <atomic>
#include <cstring>
#include <iterator>
#include <new>
#include <utility>
#include "nvn_app.h"
#include "nvn_gpu_internal.h"
#include "nxrt/log.h"
NXTEST_GROUP(gfx_nvn_parallel_split)

namespace backend = nxrt::nvn::be::gpu;

NXTEST(split_handoff_and_slot_reuse) {
    nvnapp::App app;
    nvnapp::App::Opts opts;
    opts.width = 64;
    opts.height = 48;
    REQUIRE(app.init(opts));
    const auto before = backend::split_count();
    int submitted = 0;
    // More than a full slot rotation. The final signalled submission covers the earlier parts.
    for (int i = 0; i < 48; ++i) {
        backend::run_frame_sync([&](backend::Frame& f) {
            for (int j = 0; j < 3; ++j) if (backend::split_submission(f)) ++submitted;
        });
    }
    CHECK_EQ(submitted, 144);
    CHECK_EQ(backend::split_count() - before, 144u);
}

// The queue refuses one of the parts. Taken at the second try: all is as without a refusal. Refused again: no further part runs, and the next submission can
// use the slot again. The same when there is no memory for a line about it.
static struct {
    PFN_vkQueueSubmit2 real;
    int refuse, times, calls;             // the so-manieth buffer from now on, and how often in a row; buffers handed over
} g_queue;
static VkResult VKAPI_PTR hand_over(VkQueue q, uint32_t n, const VkSubmitInfo2* s, VkFence f) {
    if (n && s->commandBufferInfoCount) {
        ++g_queue.calls;
        if (g_queue.refuse && !--g_queue.refuse) {
            if (--g_queue.times > 0) g_queue.refuse = 1;
            return VK_ERROR_OUT_OF_DEVICE_MEMORY;
        }
    }
    return g_queue.real(q, n, s, f);
}

NXTEST(a_part_that_the_queue_refuses) {
    nvnapp::App app;
    nvnapp::App::Opts opts;
    opts.width = 64;
    opts.height = 48;
    REQUIRE(app.init(opts));
    int made = 0;
    const auto frame = [&](int refuse, int times = 0) {
        made = g_queue.calls = 0;
        g_queue.refuse = refuse;
        g_queue.times = times;
        backend::run_frame_sync([&](backend::Frame& f) {
            for (int i = 0; i < 3; ++i) made += backend::split_submission(f);
        });
    };
    frame(0);
    app.finish();
    g_queue.real = std::exchange(vkQueueSubmit2, hand_over);
    static std::atomic<int> thrown{0};
    for (const bool no_lines : {false, true}) for (int refuse = 1; refuse <= 3; ++refuse) {
        thrown = 0;
        if (no_lines) nxrt::log_set_sink([](nxrt::LogLevel, const char* line, void*) {
            const char* const lines[] = {"the queue refused it for want of memory", "vkQueueSubmit2 of a split submission failed (", ": recording threw ("};
            if (std::none_of(std::begin(lines), std::end(lines), [&](const char* l) { return std::strstr(line, l); })) return;
            ++thrown;
            throw std::bad_alloc();
        }, nullptr);
        frame(refuse, 1);
        CHECK_EQ(made, 3);
        CHECK_EQ(g_queue.calls, 5);            // four, and the one that was refused
        frame(refuse, 2);
        CHECK_EQ(made, refuse - 1);
        CHECK_EQ(g_queue.calls, refuse + 2);   // and an emptied one, so that every wait for this submission ends
        for (int i = 0; i < 6; ++i) {     // more than there are slots
            frame(0);
            CHECK_EQ(made, 3);
            CHECK_EQ(g_queue.calls, 4);
        }
        app.finish();
        nxrt::log_set_sink(nullptr, nullptr);
        CHECK_EQ(thrown.load(), no_lines ? 4 : 0);   // once taken at the second try, once refused again, given up and left out
    }
    app.finish();
    vkQueueSubmit2 = g_queue.real;
    const auto v = app.validation();
    if (!v.first_error.empty()) std::printf("      first error: %s\n", v.first_error.c_str());
    CHECK_EQ(v.errors, 0ull);
}
