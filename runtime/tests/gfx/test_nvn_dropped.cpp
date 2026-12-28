// SPDX-License-Identifier: GPL-3.0-or-later
// A submission whose commands are thrown away (an exception while it is recorded, or a buffer that the driver does not end): what those commands were to
// bring into the device-local copies of the game's memory is not taken for current there (nvn_gpu_pool.cpp, pool_settle).
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <functional>
#include <stdexcept>

#include "nvn_app.h"
#include "nvn_gpu_internal.h"
#include "nxrt/config.h"
#include "nxrt/memory.h"

NXTEST_GROUP(gfx_nvn_dropped)

using namespace nxrt;
using nvn::be::gpu::Frame;
namespace gpu = nvn::be::gpu;

namespace {

constexpr uint64_t kPage = 4096, kBytes = 4 * kPage;

PFN_vkEndCommandBuffer g_end;
std::atomic<VkCommandBuffer> g_refuse{VK_NULL_HANDLE};   // no other one: the GPU transcoder's self-test at the start ends buffers on its own thread
VKAPI_ATTR VkResult VKAPI_CALL refusing_end(VkCommandBuffer cb) {
    const VkResult r = g_end(cb);      // so that validation knows it as ended
    VkCommandBuffer refuse = cb;
    return g_refuse.compare_exchange_strong(refuse, VK_NULL_HANDLE) ? VK_ERROR_OUT_OF_HOST_MEMORY : r;
}

enum class How { Kept, Thrown, NotEnded };

struct Memory {
    nvnapp::App app;
    NVNmemoryPool pool{};
    gfx::Buffer out;
    uint8_t* base = nullptr;
    bool make() {
        config_set("nvn", "pool_mirror_mb", "64");      // on a card with little memory as well
        // The writes to it are only seen in the game's own heap. That has a fixed address: before the device, whose driver could put something there.
        mem::shutdown();
        constexpr uint64_t size = 1ull << 20;
        if (!mem::init() || !mem::heap_create(64ull << 20) || !mem::heap_commit(0, size)) return false;
        nvnapp::App::Opts o;
        o.width = o.height = 64;
        if (!app.init(o)) return false;
        base = reinterpret_cast<uint8_t*>(mem::kHeapBase);
        std::memset(base, 0, size);
        NVNmemoryPoolBuilder b;
        app.api.nvnMemoryPoolBuilderSetDevice(&b, app.device.get());
        app.api.nvnMemoryPoolBuilderSetDefaults(&b);
        app.api.nvnMemoryPoolBuilderSetStorage(&b, base, size);
        app.api.nvnMemoryPoolBuilderSetFlags(&b, NVN_MEMORY_POOL_FLAGS_CPU_UNCACHED | NVN_MEMORY_POOL_FLAGS_GPU_CACHED);
        return app.api.nvnMemoryPoolInitialize(&pool, &b) &&
               app.dev->create_buffer(kBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, gfx::MemoryUse::Readback, &out, "test") == VK_SUCCESS;
    }
    void close() {
        app.finish();
        if (out) app.dev->destroy_buffer(out);
        app.api.nvnMemoryPoolFinalize(&pool);
        const auto v = app.validation();
        if (!v.first_error.empty()) std::printf("      first error: %s\n", v.first_error.c_str());
        CHECK_EQ(v.errors, 0ull);
        CHECK_EQ(v.warnings, 0ull);
        app.shutdown();
        mem::shutdown();
    }
    // One submission as the replay makes it. Thrown: before the end of its recording, NotEnded: after it.
    void submit(How how, const std::function<void(Frame&)>& record) {
        gpu::run_frame_sync([&](Frame& f) {
            gpu::mirror_begin_submit(f, true);
            record(f);
            if (how == How::Thrown) throw std::runtime_error("test");
            gpu::out_end_submit(f.cb, f.serial);
            if (how == How::NotEnded) {
                g_refuse = f.cb;                        // of its last part
                g_end = vkEndCommandBuffer;             // before the exchange: another thread may call it at once
                vkEndCommandBuffer = refusing_end;
            }
        });
        if (how == How::NotEnded) {
            CHECK(!g_refuse.load());
            vkEndCommandBuffer = g_end;
        }
    }
    static void barrier(Frame& f) {
        VkMemoryBarrier2 b = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        b.srcStageMask = b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        b.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
        VkDependencyInfo d = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        d.memoryBarrierCount = 1;
        d.pMemoryBarriers = &b;
        vkCmdPipelineBarrier2(f.cb, &d);
    }
    // What a draw reads there; -1: not the same everywhere. from_copy: it reads it from the copy.
    int drawn(uint8_t* p, bool* from_copy = nullptr) {
        submit(How::Kept, [&](Frame& f) {
            const uint64_t at = reinterpret_cast<uint64_t>(p);
            const gpu::BufRef r = gpu::resolve_read(at, kBytes, gpu::kReadVertex);
            CHECK(r.ok);
            if (from_copy) *from_copy = r.buffer == gpu::mirror_span(at, kBytes).buf;
            barrier(f);
            const VkBufferCopy c = {r.offset, 0, kBytes};
            vkCmdCopyBuffer(f.cb, r.buffer, out.buffer, 1, &c);
        });
        app.dev->invalidate_buffer(out);
        return same(static_cast<const uint8_t*>(out.mapped));
    }
    static int same(const uint8_t* p) {
        return std::all_of(p, p + kBytes, [&](uint8_t v) { return v == p[0]; }) ? int{p[0]} : -1;
    }
    // A dispatch that writes the range in the copy, as the replay binds it.
    static void result(Frame& f, uint8_t* p, uint32_t v) {
        const uint64_t at = reinterpret_cast<uint64_t>(p);
        barrier(f);
        CHECK(gpu::out_servable(at, kBytes) || gpu::mirror_fill(f.cb, at, kBytes, nullptr));
        const gpu::MirrorSpan s = gpu::mirror_span(at, kBytes);
        REQUIRE(s.buf);
        gpu::note_gpu_write(at, kBytes, gpu::kWriteStorage);
        barrier(f);
        vkCmdFillBuffer(f.cb, s.buf, s.offset, kBytes, v * 0x01010101u);
        gpu::out_add(at, kBytes, s.buf, s.offset, gpu::resolve_buffer(at, kBytes));
    }
};

}  // namespace

NXTEST(what_a_dropped_submission_was_to_copy) {
    Memory m;
    REQUIRE(m.make());
    bool copy = false;
    uint8_t* p = m.base;
    std::memset(p, 0x11, kBytes);
    for (int i = 0; i < 3; ++i) CHECK_EQ(m.drawn(p, &copy), 0x11);
    if (!copy) {
        nxtest::skip("this GPU has no copies of the game's memory");
        m.close();
        return;
    }
    uint8_t v = 0x20;
    for (const How how : {How::Thrown, How::NotEnded}) {
        // the pages that draws wanted
        p += kBytes;
        std::memset(p, ++v, kBytes);
        for (int i = 0; i < 2; ++i) CHECK_EQ(m.drawn(p), int{v});
        std::memset(p, ++v, kBytes);
        CHECK_EQ(m.drawn(p, &copy), int{v});
        CHECK(!copy);
        m.submit(how, [](Frame&) {});
        for (int i = 0; i < 3; ++i) CHECK_EQ(m.drawn(p, &copy), int{v});
        CHECK(copy);                                    // and it is copied again
        // the pages that a dispatch wanted
        p += kBytes;
        std::memset(p, ++v, kBytes);
        m.submit(how, [&](Frame& f) { CHECK(gpu::mirror_fill(f.cb, reinterpret_cast<uint64_t>(p), kBytes, nullptr)); });
        CHECK_EQ(m.drawn(p), int{v});
        // what was to be written into both
        p += kBytes;
        std::memset(p, ++v, kBytes);
        m.submit(how, [&](Frame& f) {
            const uint64_t at = reinterpret_cast<uint64_t>(p);
            const gpu::MirrorSpan s = gpu::mirror_span(at, kBytes);
            const gpu::BufRef r = gpu::resolve_buffer(at, kBytes);
            REQUIRE(s.buf && r.ok);
            gpu::note_gpu_write(at, kBytes, gpu::kWriteStorage);
            vkCmdFillBuffer(f.cb, s.buf, s.offset, kBytes, 0xeeeeeeee);
            vkCmdFillBuffer(f.cb, r.buffer, r.offset, kBytes, 0xeeeeeeee);
            gpu::mirror_span_written(at, kBytes);
        });
        CHECK_EQ(m.drawn(p), int{v});
    }
    m.close();
}

NXTEST(results_of_a_dropped_submission) {
    Memory m;
    REQUIRE(m.make());
    bool copy = false;
    for (int i = 0; i < 3; ++i) m.drawn(m.base, &copy);
    if (!copy) {
        nxtest::skip("this GPU has no copies of the game's memory");
        m.close();
        return;
    }
    // compute_out_fault_eager sends small results back at once after two reads by the CPU: each case has ranges of its own, and they are read last
    struct Seen { uint8_t* p; int want; };
    std::vector<Seen> seen;
    uint8_t* p = m.base;
    const auto check = [&](int want) {
        CHECK_EQ(m.drawn(p), want);
        seen.push_back({p, want});
    };
    for (const How how : {How::Thrown, How::NotEnded}) {
        // one that they were to make
        std::memset(p += kBytes, 0x31, kBytes);
        m.submit(how, [&](Frame& f) { Memory::result(f, p, 0xee); });
        check(0x31);
        // an earlier one that they were to copy back
        std::memset(p += kBytes, 0x32, kBytes);
        m.submit(How::Kept, [&](Frame& f) { Memory::result(f, p, 0x33); });
        m.submit(how, [&](Frame& f) { CHECK(gpu::out_flush(f.cb, reinterpret_cast<uint64_t>(p), kBytes, gpu::kOutOther) != 0); });
        check(0x33);
        // an earlier one that they were to make anew
        std::memset(p += kBytes, 0x34, kBytes);
        m.submit(How::Kept, [&](Frame& f) { Memory::result(f, p, 0x35); });
        m.submit(how, [&](Frame& f) { Memory::result(f, p, 0xee); });
        check(0x35);
        // copied back, then made anew
        std::memset(p += kBytes, 0x36, kBytes);
        m.submit(How::Kept, [&](Frame& f) { Memory::result(f, p, 0x37); });
        m.submit(how, [&](Frame& f) {
            gpu::out_flush(f.cb, reinterpret_cast<uint64_t>(p), kBytes, gpu::kOutOther);
            Memory::result(f, p, 0xee);
        });
        check(0x37);
        // made by a part that the GPU has already, then anew by the one that is dropped
        std::memset(p += kBytes, 0x38, kBytes);
        bool parts = false;
        m.submit(how, [&](Frame& f) {
            Memory::result(f, p, 0x39);
            parts = gpu::split_submission(f);
            Memory::result(f, p, 0xee);
        });
        check(parts ? 0x39 : 0x38);
        CHECK(parts);
        // made by such a part and copied back by the one that is dropped, which then makes it anew or not
        for (const bool anew : {false, true}) {
            std::memset(p += kBytes, 0x3a, kBytes);
            m.submit(how, [&](Frame& f) {
                Memory::result(f, p, 0x3b);
                parts = gpu::split_submission(f);
                CHECK(gpu::out_flush(f.cb, reinterpret_cast<uint64_t>(p), kBytes, gpu::kOutOther) != 0);
                if (anew) Memory::result(f, p, 0xee);
            });
            check(parts ? 0x3b : 0x3a);
        }
    }
    for (const Seen& s : seen) CHECK_EQ(Memory::same(s.p), s.want);          // what the CPU reads
    m.close();
}
