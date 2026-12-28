// SPDX-License-Identifier: GPL-3.0-or-later
// A submission that the queue refuses for want of memory gets one second try (submit_again.h). Taken then: nothing differs from a run without a refusal.
// Refused again: its commands never run, and all that waits for it goes on. A lost device gets no second try.
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <future>
#include <new>
#include <thread>
#include <utility>
#include <vector>

#include "gfx_test_util.h"
#include "nvn_app.h"
#include "nxrt/config.h"
#include "nxrt/log.h"
#include "submit_again.h"
NXTEST_GROUP(gfx_submit_again)

namespace {

using namespace nxrt;

// The driver, which refuses what a test asks it to refuse. After the app's init, and gone before its end.
struct Driver {
    VkResult answer = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    VkResult wait_answer = VK_SUCCESS;           // of the wait before the second try; VK_SUCCESS: the real one's
    std::atomic<int> times{0};                   // so many submissions from the next one that `wanted` takes, in a row
    int min_buffers = 1;
    bool only_copies = false;                    // only one with a copy out of an image: what is made at its first use has commands of its own
    std::mutex* queue = nullptr;
    int refused = 0, waits = 0, fence_waits = 0, host_signals = 0;   // waits: only those between a refusal and the second try
    bool queue_was_free = true, same = true;     // while it waited; the second try names what the first did
    bool in_time = true;                         // no wait was asked to last longer than the limit
    bool fake = false;                           // only submissions without a queue are refused, and none of them goes to the real driver

    Driver() {
        me = this;
        submit = std::exchange(vkQueueSubmit2, [](VkQueue q, uint32_t n, const VkSubmitInfo2* s, VkFence f) -> VkResult { return me->take(q, n, s, f); });
        wait = std::exchange(vkWaitSemaphores, [](VkDevice d, const VkSemaphoreWaitInfo* i, uint64_t ns) -> VkResult {
            if (!me->between()) return me->wait(d, i, ns);
            ++me->waits;
            me->in_time = me->in_time && ns <= gfx::kSubmitAgainWaitNs;
            // another thread, as a mutex may not be tried by the one that holds it
            if (me->queue) me->queue_was_free = me->queue_was_free && std::async(std::launch::async, [] {
                // others hold it too, but not for long
                for (const auto t0 = std::chrono::steady_clock::now(); std::chrono::steady_clock::now() - t0 < std::chrono::seconds(2); std::this_thread::yield())
                    if (me->queue->try_lock()) {
                        me->queue->unlock();
                        return true;
                    }
                return false;
            }).get();
            if (me->wait_answer == VK_SUCCESS) return me->wait(d, i, ns);
            me->waiting = std::thread::id();
            return me->wait_answer;
        });
        fences = std::exchange(vkWaitForFences, [](VkDevice d, uint32_t n, const VkFence* f, VkBool32 all, uint64_t ns) -> VkResult {
            if (me->between()) {
                ++me->fence_waits;
                me->in_time = me->in_time && ns <= gfx::kSubmitAgainWaitNs;
            }
            return me->fences(d, n, f, all, ns);
        });
        signal = std::exchange(vkSignalSemaphore, [](VkDevice d, const VkSemaphoreSignalInfo* i) -> VkResult {
            ++me->host_signals;
            return me->signal(d, i);
        });
        copy = std::exchange(vkCmdCopyImageToBuffer, [](VkCommandBuffer cb, VkImage i, VkImageLayout l, VkBuffer b, uint32_t n, const VkBufferImageCopy* r) {
            me->copies = cb;
            me->copy(cb, i, l, b, n, r);
        });
    }
    ~Driver() {
        vkQueueSubmit2 = submit;
        vkWaitSemaphores = wait;
        vkWaitForFences = fences;
        vkSignalSemaphore = signal;
        vkCmdCopyImageToBuffer = copy;
    }
    void refuse(int n, VkResult with = VK_ERROR_OUT_OF_DEVICE_MEMORY) {
        answer = with;
        times = n;
        refused = waits = fence_waits = host_signals = 0;
        queue_was_free = same = in_time = true;
        last.clear();
        waiting = std::thread::id();
    }

private:
    bool between() const { return waiting.load() == std::this_thread::get_id(); }
    VkResult take(VkQueue q, uint32_t n, const VkSubmitInfo2* s, VkFence f) {
        if (fake) {                              // the test's own submissions have no queue
            if (q) return submit(q, n, s, f);
            if (times.load() <= 0) return VK_SUCCESS;
            --times;
            ++refused;
            return answer;
        }
        bool wanted = n && static_cast<int>(s->commandBufferInfoCount) >= min_buffers;
        bool has_copy = false;
        for (uint32_t k = 0; wanted && k < s->commandBufferInfoCount; ++k) has_copy |= s->pCommandBufferInfos[k].commandBuffer == copies;
        if (only_copies) wanted = wanted && has_copy;
        if (wanted) {
            std::vector<uint64_t> now{reinterpret_cast<uint64_t>(f)};
            for (uint32_t k = 0; k < s->commandBufferInfoCount; ++k) now.push_back(reinterpret_cast<uint64_t>(s->pCommandBufferInfos[k].commandBuffer));
            for (uint32_t k = 0; k < s->waitSemaphoreInfoCount; ++k) now.insert(now.end(), {reinterpret_cast<uint64_t>(s->pWaitSemaphoreInfos[k].semaphore), s->pWaitSemaphoreInfos[k].value});
            for (uint32_t k = 0; k < s->signalSemaphoreInfoCount; ++k) now.insert(now.end(), {reinterpret_cast<uint64_t>(s->pSignalSemaphoreInfos[k].semaphore), s->pSignalSemaphoreInfos[k].value});
            if (!last.empty()) same = same && now == last;     // right after a refusal
            last.clear();
            waiting = std::thread::id();
            if (times.load() > 0) {
                if (!refused) last = std::move(now);
                if (!refused && answer != VK_ERROR_DEVICE_LOST) waiting = std::this_thread::get_id();
                --times;
                ++refused;
                return answer;
            }
        }
        return submit(q, n, s, f);
    }
    static inline Driver* me = nullptr;
    VkCommandBuffer copies = VK_NULL_HANDLE;
    std::vector<uint64_t> last;
    std::atomic<std::thread::id> waiting{};      // the thread whose submission was refused, until its second try
    PFN_vkQueueSubmit2 submit;
    PFN_vkWaitSemaphores wait;
    PFN_vkWaitForFences fences;
    PFN_vkSignalSemaphore signal;
    PFN_vkCmdCopyImageToBuffer copy;
};

// No memory for a line about a refused submission either: writing it throws.
struct NoLines {
    static inline std::atomic<int> thrown{0};
    explicit NoLines(bool on) {
        thrown = 0;
        if (on) log_set_sink([](LogLevel, const char* line, void*) {
            // not all lines that name the call: the validation layer's and those about exceptions are written inside of other code
            if (!std::strstr(line, "the queue refused it for want of memory") && !std::strstr(line, "vkQueueSubmit2 failed (")) return;
            ++thrown;
            throw std::bad_alloc();
        }, nullptr);
    }
    ~NoLines() { log_set_sink(nullptr, nullptr); }
};

struct Try {
    const char* name;
    int refusals;
    VkResult with;
    bool taken;              // in the end
};
constexpr Try kTries[] = {
    {"never refused", 0, VK_SUCCESS, true},
    {"refused once, device memory", 1, VK_ERROR_OUT_OF_DEVICE_MEMORY, true},
    {"refused once, host memory", 1, VK_ERROR_OUT_OF_HOST_MEMORY, true},
    {"refused twice", 2, VK_ERROR_OUT_OF_DEVICE_MEMORY, false},
    {"the device is lost", 1, VK_ERROR_DEVICE_LOST, false},
};

int same(const uint8_t* p, size_t n) {           // -1: not the same everywhere
    for (size_t i = 1; i < n; ++i)
        if (p[i] != p[0]) return -1;
    return p[0];
}

}  // namespace

// The rule by itself, also for a device that is lost at the present, which ends the program there.
NXTEST(one_second_try_and_only_for_want_of_memory) {
    nvnapp::App app;                             // for the driver's functions
    REQUIRE(app.init());
    app.finish();
    {
        Driver driver;
        driver.fake = true;
        std::mutex queue;
        const auto run = [&](int refusals, VkResult with, VkResult waited, int* waits) {
            driver.refuse(refusals, with);
            VkCommandBufferSubmitInfo cb = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
            VkSubmitInfo2 si = {VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
            si.commandBufferInfoCount = 1;
            si.pCommandBufferInfos = &cb;
            *waits = 0;
            std::unique_lock<std::mutex> lock(queue);
            const VkResult r = gfx::submit_or_again(VK_NULL_HANDLE, si, VK_NULL_HANDLE, lock, "a test", [&](uint64_t) {
                ++*waits;
                CHECK(!lock.owns_lock());
                return waited;
            });
            CHECK(lock.owns_lock());
            return r;
        };
        int waits = 0;
        for (const bool no_lines : {false, true}) {
            const NoLines none(no_lines);
            for (const VkResult no : {VK_ERROR_OUT_OF_HOST_MEMORY, VK_ERROR_OUT_OF_DEVICE_MEMORY}) {
                for (const VkResult waited : {VK_SUCCESS, VK_TIMEOUT, VK_ERROR_OUT_OF_HOST_MEMORY}) {
                    CHECK_EQ(run(1, no, waited, &waits), VK_SUCCESS);
                    CHECK_EQ(driver.refused, 1);
                    CHECK_EQ(waits, 1);
                    CHECK_EQ(run(5, no, waited, &waits), no);
                    CHECK_EQ(driver.refused, 2);             // two tries, never a third
                    CHECK_EQ(waits, 1);
                }
                CHECK_EQ(run(1, no, VK_ERROR_DEVICE_LOST, &waits), VK_ERROR_DEVICE_LOST);   // lost while it waits
                CHECK_EQ(driver.refused, 1);
                CHECK_EQ(driver.times.load(), 0);
            }
            for (const VkResult no : {VK_ERROR_DEVICE_LOST, VK_ERROR_UNKNOWN}) {
                CHECK_EQ(run(5, no, VK_SUCCESS, &waits), no);
                CHECK_EQ(driver.refused, 1);
                CHECK_EQ(waits, 0);
            }
            CHECK_EQ(run(0, VK_SUCCESS, VK_SUCCESS, &waits), VK_SUCCESS);
            CHECK_EQ(waits, 0);
            CHECK_EQ(NoLines::thrown.load(), no_lines ? 14 : 0);     // one for each refusal for want of memory
        }
    }
    app.shutdown();
}

// A submission of the game: it brings a texture in from memory, clears another one and copies the first out. What it shows, and what the ones after it find.
NXTEST(a_submission_of_the_game) {
    nvnapp::App app;
    nvnapp::App::Opts o;
    o.width = o.height = 64;
    REQUIRE(app.init(o));
    constexpr int kSide = 16;
    constexpr size_t kBytes = kSide * kSide * 4;
    const NVNcopyRegion all = {0, 0, 0, kSide, kSide, 1};
    auto& api = app.api;
    {
        Driver driver;
        driver.only_copies = true;
        driver.queue = &app.dev->queue_mutex();
        for (const bool no_lines : {false, true}) for (const Try& t : kTries) {
            const NoLines none(no_lines);
            const auto before = app.validation().errors;
            auto tex = app.make_texture_2d(NVN_FORMAT_RGBA8, kSide, kSide), target = app.make_texture_2d(NVN_FORMAT_RGBA8, kSide, kSide);
            auto cb = app.make_cmdbuf();
            REQUIRE(tex && target && cb);
            nvnapp::App::Buf out = app.make_buffer(kBytes);
            const auto write = [&](uint8_t v) {
                std::memset(tex->memory(), v, tex->size);
                api.nvnMemoryPoolFlushMappedRange(tex->pool->obj.get(), static_cast<ptrdiff_t>(tex->offset), tex->size);
            };
            const auto submit = [&](NVNtexture* from, bool clear) {
                std::memset(out.ptr, 0xee, kBytes);
                NVNcommandBuffer* c = cb->obj.get();
                api.nvnCommandBufferBeginRecording(c);
                api.nvnCommandBufferSetCopyRowStride(c, kSide * 4);
                if (clear) {
                    const NVNtexture* to = target->obj.get();
                    const float white[4] = {1, 1, 1, 1};
                    api.nvnCommandBufferSetRenderTargets(c, 1, &to, nullptr, nullptr, nullptr);
                    api.nvnCommandBufferSetScissor(c, 0, 0, kSide, kSide);
                    api.nvnCommandBufferClearColor(c, 0, white, NVN_CLEAR_COLOR_MASK_RGBA);
                }
                api.nvnCommandBufferCopyTextureToBuffer(c, from, nullptr, &all, out.address, NVN_COPY_FLAGS_NONE);
                app.end_and_submit(*cb);
                app.finish();
                return same(out.ptr, kBytes);
            };
            write(0x11);
            CHECK_EQ(submit(tex->obj.get(), false), 0x11);
            write(0x22);
            driver.refuse(t.refusals, t.with);
            const int at_once = submit(tex->obj.get(), true);
            const int refused = driver.refused, waits = driver.waits, host_signals = driver.host_signals;
            const bool free_and_in_time = driver.queue_was_free && driver.in_time;
            CHECK_EQ(NoLines::thrown > 0, no_lines && t.refusals > 0);
            driver.refuse(0);
            const int later = submit(tex->obj.get(), false), cleared = submit(target->obj.get(), false);
            std::printf("    %s: %d, afterwards %d, the cleared one %d; %d refusals, %d waits, %d signals of our own\n", t.name, at_once, later, cleared, refused, waits, host_signals);
            CHECK_EQ(refused, t.refusals);
            CHECK_EQ(waits, t.refusals && t.with != VK_ERROR_DEVICE_LOST ? 1 : 0);
            CHECK_EQ(host_signals, t.taken ? 0 : 1);     // else the timeline is signalled by the queue
            CHECK(free_and_in_time);
            if (t.taken) {
                CHECK_EQ(at_once, 0x22);
                CHECK_EQ(later, 0x22);
                CHECK_EQ(cleared, 0xff);
            } else {
                CHECK_EQ(at_once, 0xee);                 // nothing of it ran
            }
            write(0x33);                                 // whatever was lost: the next write is there, and more submissions than there are slots
            for (int i = 0; i < 6; ++i) CHECK_EQ(submit(tex->obj.get(), true), 0x33);
            CHECK_EQ(submit(target->obj.get(), false), 0xff);
            // After one that never ran the runtime still takes the layouts for the ones that it asked for, which the layers report. It has always been so.
            if (t.taken) CHECK_EQ(app.validation().errors, before);
        }
        // The wait before the second try ends without what it waited for, or finds the device lost.
        auto tex = app.make_texture_2d(NVN_FORMAT_RGBA8, kSide, kSide);
        auto cb = app.make_cmdbuf();
        REQUIRE(tex && cb);
        nvnapp::App::Buf out = app.make_buffer(kBytes);
        std::memset(tex->memory(), 0x44, tex->size);
        const auto before = app.validation().errors;
        for (const VkResult waited : {VK_TIMEOUT, VK_ERROR_DEVICE_LOST}) {
            std::memset(out.ptr, 0xee, kBytes);
            driver.refuse(1);
            driver.wait_answer = waited;
            api.nvnCommandBufferBeginRecording(cb->obj.get());
            api.nvnCommandBufferCopyTextureToBuffer(cb->obj.get(), tex->obj.get(), nullptr, &all, out.address, NVN_COPY_FLAGS_NONE);
            app.end_and_submit(*cb);
            app.finish();
            driver.wait_answer = VK_SUCCESS;
            CHECK_EQ(driver.refused, 1);
            CHECK_EQ(driver.waits, 1);
            CHECK_EQ(driver.host_signals, waited == VK_TIMEOUT ? 0 : 1);
            CHECK_EQ(same(out.ptr, kBytes), waited == VK_TIMEOUT ? 0x44 : 0xee);
            if (waited == VK_TIMEOUT) CHECK_EQ(app.validation().errors, before);
        }
    }
    app.finish();
}

// [nvn] submit_batch = frame, as under Wine: the game's submissions go with the present, in one.
NXTEST(a_frame_that_goes_with_the_present) {
    config_set("nvn", "submit_batch", "frame");
    nvnapp::App app;
    nvnapp::App::Opts o;
    o.width = o.height = 64;
    const bool made = app.init(o);
    config_set("nvn", "submit_batch", "auto");
    REQUIRE(made);
    auto& api = app.api;
    std::vector<uint8_t> px;
    int n = 0;
    const auto frame = [&](uint8_t* rgb) {
        const int idx = app.acquire();
        auto cb = app.make_cmdbuf();
        if (idx < 0 || !cb) return false;
        const float colour[4] = {n % 2 ? 1.0f : 0.0f, n % 3 ? 1.0f : 0.0f, n % 5 ? 1.0f : 0.0f, 1.0f};
        for (int i = 0; i < 3; ++i) rgb[i] = colour[i] > 0 ? 255 : 0;
        ++n;
        const NVNtexture* to = app.window_textures[static_cast<size_t>(idx)]->obj.get();
        NVNcommandBuffer* c = cb->obj.get();
        api.nvnCommandBufferBeginRecording(c);
        api.nvnCommandBufferSetRenderTargets(c, 1, &to, nullptr, nullptr, nullptr);
        api.nvnCommandBufferSetScissor(c, 0, 0, 64, 64);
        api.nvnCommandBufferClearColor(c, 0, colour, NVN_CLEAR_COLOR_MASK_RGBA);
        app.end_and_submit(*cb);
        return app.present_and_capture(idx, &px);
    };
    const auto right = [&](const uint8_t* rgb) {
        for (size_t i = 0; i + 3 < px.size(); i += 4)
            if (std::memcmp(&px[i], rgb, 3) != 0) return false;
        return !px.empty();
    };
    uint8_t rgb[3];
    for (int i = 0; i < 6; ++i) CHECK(frame(rgb) && right(rgb));
    {
        Driver driver;
        driver.min_buffers = 2;                  // the present's own and the game's
        driver.queue = &app.dev->queue_mutex();
        for (const bool no_lines : {false, true}) for (const Try& t : kTries) {
            if (t.with == VK_ERROR_DEVICE_LOST) continue;   // ends the program there
            const NoLines none(no_lines);
            driver.refuse(t.refusals, t.with);
            CHECK(frame(rgb));
            const bool shown = right(rgb);
            std::printf("    %s: %d refusals, %d signals of our own, the picture %s\n", t.name, driver.refused, driver.host_signals, shown ? "is right" : "is not there");
            CHECK_EQ(driver.refused, t.refusals);
            CHECK_EQ(driver.host_signals, t.taken ? 0 : 1);
            CHECK(driver.same);
            CHECK_EQ(driver.waits, t.refusals ? 1 : 0);          // for the game's work of the frames before
            CHECK_EQ(driver.fence_waits > 0, t.refusals > 0);    // and for these frames
            CHECK_EQ(NoLines::thrown > 0, no_lines && t.refusals > 0);
            CHECK(driver.queue_was_free);
            CHECK(driver.in_time);
            if (t.taken) CHECK(shown);
            driver.refuse(0);
            for (int i = 0; i < 6; ++i) CHECK(frame(rgb) && right(rgb));
        }
    }
    app.finish();
    const auto v = app.validation();
    if (!v.first_error.empty()) std::printf("      first error: %s\n", v.first_error.c_str());
    CHECK_EQ(v.errors, 0ull);
}

// With a window: the submission waits for the image and signals the present, both with semaphores that must not be used twice.
NXTEST(the_present_of_a_window) {
    using namespace gfxtest;
    std::unique_ptr<Driver> driver;
    int bad = 0;
    SceneRunDesc d = base_desc();
    d.headless = false;
    d.width = 320;
    d.height = 180;
    d.frames = 80;
    d.per_frame = [&](uint64_t frame, Renderer&) {
        if (frame < 10) return;
        if (!driver) driver = std::make_unique<Driver>();
        const uint64_t at = (frame - 10) % 10;
        const int want = (frame - 10) / 10 % 2 ? 2 : 1;       // once, twice, once ...
        if (frame >= 70) driver.reset();
        else if (at == 0) driver->refuse(want);
        else if (at == 5) bad += driver->refused != want || !driver->same || !driver->fence_waits || !driver->in_time;
    };
    const SceneRunResult r = run_scene(d);
    driver.reset();
    print_result("refused now and then", r);
    REQUIRE(r.ok);
    CHECK_EQ(bad, 0);
    CHECK_EQ(r.frames, 80ull);
    CHECK_EQ(r.renderer.presents, r.renderer.frames);         // also of a frame that was refused twice: an empty one stands in
    CHECK_EQ(r.validation.errors, 0ull);
}
