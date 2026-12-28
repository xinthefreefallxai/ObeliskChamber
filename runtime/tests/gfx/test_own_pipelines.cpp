// SPDX-License-Identifier: GPL-3.0-or-later
// The pipelines of our own renderer (src/gfx/own/own_pipelines.h), headless: what is kept in the file is used by the next start, a file that is not ours
// is refused and written anew, a salt leaves it alone, nobody else can spoil it while it is written, and a failure for lack of memory is not for good.
// Validation must report nothing.
#include <process.h>
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "nvn/nvn_pipeline.h"
#include "nvn_present_pass.h"
#include "nxrt/config.h"
#include "nxrt/diag.h"
#include "nxrt/gfx.h"
#include "nxrt/log.h"
#include "nxrt/own_scene.h"
#include "nxrt/runtime.h"
#include "own/own_orders.h"
#include "own/own_pipelines.h"
#include "own/own_renderer.h"
#include "sdr_output.h"
#include "test_framework.h"
#include "vk_gauges.h"
NXTEST_GROUP(gfx_own_pipelines)

using namespace nxrt;
using namespace nxrt::gfx;

namespace {
constexpr uint32_t kW = 96, kH = 64;
constexpr uint64_t kBase = 0x5a00000000ull;   // the made-up address of the test's geometry buffer
struct Vertex { float p[3], n[3]; };
struct Mesh {                                 // a unit square around 0 that faces the camera
    Vertex v[4] = {{{-0.5f, -0.5f, 0}, {0, 0, 1}}, {{0.5f, -0.5f, 0}, {0, 0, 1}}, {{-0.5f, 0.5f, 0}, {0, 0, 1}}, {{0.5f, 0.5f, 0}, {0, 0, 1}}};
    uint16_t list[6] = {0, 1, 2, 2, 1, 3};
};
Buffer g_mesh;
own::Range resolve(uint64_t address, uint64_t bytes, bool) {
    if (address < kBase || address - kBase + bytes > sizeof(Mesh)) return {};
    return {g_mesh.buffer, address - kBase, true};
}

// A wall 10 m away over the middle of the picture. mask: the people mask is wanted, so the solid things also write the surface images.
own::FrameScene wall(bool mask = false) {
    auto s = std::make_shared<own::Scene>();
    s->width = kW;
    s->height = kH;
    const float m[16] = {2.0f * kH / kW, 0, 0, 0, 0, 2, 0, 0, 0, 0, 0, 0.1f, 0, 0, -1, 0};
    std::memcpy(s->view_projection, m, sizeof m);
    const auto attr = [](uint32_t offset) { return own::Attribute{kBase + offset, sizeof(Vertex) * 4 - offset, sizeof(Vertex), VK_FORMAT_R32G32B32_SFLOAT}; };
    own::Geometry g;
    g.index_address = kBase + offsetof(Mesh, list);
    g.index_count = 6;
    g.position = attr(offsetof(Vertex, p));
    g.normal = attr(offsetof(Vertex, n));
    own::Instance i;
    i.world[0] = i.world[5] = 5;
    i.world[10] = 1;
    i.world[11] = -10;
    s->draws.push_back({g, 0, 1});
    s->instances.push_back(i);
    auto e = std::make_shared<own::Effects>();
    e->bloom.strength = 0;
    if (mask) e->time_back.progress = 0.5f;
    own::FrameScene f;
    f.world = std::move(s);
    f.effects = std::move(e);
    return f;
}

// The same while it fades out in dots: some of it is left out.
own::FrameScene dotted(const own::FrameScene& scene) {
    auto s = std::make_shared<own::Scene>(*scene.world);
    s->materials.emplace_back();
    s->instances[0].material_index = 0;
    s->draws[0].dots = own::dots(0.5f, true);
    own::FrameScene dots = scene;
    dots.world = std::move(s);
    return dots;
}

// What is asked for, and what fails.
std::map<std::string, int> g_asked;
std::mutex g_asked_mutex;
std::atomic<bool> g_hold{false};              // the driver takes its time
std::string g_denied, g_held;                 // g_held: g_hold is for this one only
std::vector<std::string> g_order;             // only_ask: in this order
VkResult only_ask(const char* name) {         // and make none
    const std::lock_guard lk(g_asked_mutex);
    g_order.emplace_back(name);
    return VK_ERROR_UNKNOWN;
}
VkResult g_result = VK_ERROR_OUT_OF_DEVICE_MEMORY;
bool g_throws = false;
VkResult answer(const char* name) {
    while (g_hold && (g_held.empty() || g_held == name) && !own::pipelines_stopped()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    const std::lock_guard lk(g_asked_mutex);
    ++g_asked[name];
    if (g_throws && g_denied == name) throw std::bad_alloc();
    return !g_denied.empty() && g_denied == name ? g_result : VK_SUCCESS;
}

using Pixels = std::vector<uint8_t>;
struct Rig {
    gfxtest::SdrOutput sdr;
    std::unique_ptr<Device> dev;
    std::unique_ptr<gfx::Renderer> rend;
    nvn::be::PresentPass pass;
    own::Renderer own;

    explicit Rig(own::Final::Clock clock = std::chrono::steady_clock::now) : own(clock) {}
    bool device() {
        config_set("gfx", "own_renderer", "true");
        own::configure();
        own::pipeline_result_for_test = answer;
        g_asked.clear();
        g_denied.clear();
        g_held.clear();
        DeviceDesc dd;
        dd.validation = dd.headless = 1;
        std::string err;
        dev = Device::create(dd, &err);
        if (!dev) { std::printf("    device: %s\n", err.c_str()); return false; }
        RendererDesc rd;
        rd.headless_width = kW;
        rd.headless_height = kH;
        rend = gfx::Renderer::create(*dev, rd, &err);
        const Mesh m;
        if (!rend || !pass.init(*dev, rend->format()) ||
            dev->create_buffer(sizeof m, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT, MemoryUse::Upload, &g_mesh, "pipelines test mesh") != VK_SUCCESS)
            return false;
        std::memcpy(g_mesh.mapped, &m, sizeof m);
        dev->flush_buffer(g_mesh);
        return true;
    }
    bool frame(const own::FrameScene& scene, Pixels* px = nullptr) {
        FrameInfo fi;
        if (!rend->begin_frame(&fi)) return false;
        uint32_t w = 0, h = 0;
        if (px) rend->capture_next_frame(px, &w, &h);
        const VkImageView v = own.record(fi.cmd, fi.slot, scene, {kW, kH}, true, VK_NULL_HANDLE, resolve);
        if (v) pass.record(fi.cmd, fi.view, fi.extent, v, {kW, kH}, nullptr, false);
        rend->end_frame();
        return v != VK_NULL_HANDLE;
    }
    ~Rig() {
        own::pipeline_result_for_test = nullptr;
        if (dev) {
            dev->wait_idle();
            own::stop_pipelines(true);
            own::end_orders();
            own::stop_pipelines(false);
            g_hold = false;
            pass.shutdown();
            own.shutdown();
            own::close_pipelines();
            if (g_mesh) dev->destroy_buffer(g_mesh);
            g_mesh = {};
            rend.reset();
            const ValidationStats v = dev->validation_stats();
            if (!v.first_error.empty()) std::printf("      first error: %s\n", v.first_error.c_str());
            CHECK_EQ(v.errors, 0ull);
            CHECK_EQ(dev->memory_stats().allocations, 0ull);
        }
        config_set("gfx", "own_renderer", "false");
        own::configure();
    }
};

std::filesystem::path place() { return std::filesystem::temp_directory_path() / ("nxrt_own_pipelines_test_" + std::to_string(_getpid()) + ".bin"); }   // others may run it too
std::vector<char> bytes(const std::filesystem::path& p) {
    std::ifstream f(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), {}};
}
void write(const std::filesystem::path& p, const std::vector<char>& b) { std::ofstream(p, std::ios::binary | std::ios::trunc).write(b.data(), static_cast<std::streamsize>(b.size())); }

struct Run {
    bool ok = false;
    uint32_t made = 0, kept = 0;              // kept: or the driver does not say
    Pixels px;
};
// A whole start with the file, one picture, and the end.
Run run() {
    Run out;
    Rig r;
    if (!r.device()) return out;
    const own::PipelineCounts before = own::pipeline_counts();
    own::open_pipelines(*r.dev, place().string());
    if (!r.own.init(*r.dev)) return out;
    out.ok = r.frame(wall()) && r.frame(wall(), &out.px) && r.frame(wall());
    const own::PipelineCounts now = own::pipeline_counts();
    out.made = now.made - before.made;
    out.kept = now.kept - before.kept + (now.unsaid - before.unsaid);
    return out;
}
}  // namespace

NXTEST(the_next_start_has_them) {
    std::error_code ec;
    std::filesystem::remove(place(), ec);
    const Run first = run();
    REQUIRE(first.ok && first.made > 20);
    const bool says = first.kept < first.made;   // a driver may stay silent: then only the file and the picture tell
    const std::vector<char> file = bytes(place());
    REQUIRE(file.size() > 4096);
    const Run second = run();
    REQUIRE(second.ok);
    CHECK_EQ(second.made, first.made);
    CHECK_EQ(second.kept, second.made);
    CHECK(second.px == first.px);
    CHECK(bytes(place()) == file);            // nothing new, so it was not written again

    // Each of these is refused, and there is a good file again afterwards.
    struct Bad { const char* what; size_t at; } const bad[] = {{"not ours", 0}, {"another build", 8}, {"another length", 16}, {"damaged at the end", file.size() - 1},
                                                               {"damaged in the middle", file.size() / 2}, {"another card", 32 + 12}, {"another driver", 32 + 20}};
    const auto refused = [&](const char* what, const std::vector<char>& b) {
        write(place(), b);
        const Run r = run();
        std::printf("    %s: %u of %u kept\n", what, r.kept, r.made);
        CHECK(r.ok && (r.kept < r.made || !says) && r.px == first.px);
        const Run after = run();
        CHECK_EQ(after.kept, after.made);
    };
    for (const Bad& b : bad) {
        std::vector<char> other = file;
        other[b.at] = static_cast<char>(other[b.at] ^ 0x55);
        if (b.at >= 32 && b.at < 64) {        // the driver's header, with the right sum: it is looked at too. The sum is the one of own_pipelines.cpp
            uint64_t h = 1469598103934665603ull;
            size_t i = 32;
            for (; other.size() - i >= 8; i += 8) {
                uint64_t w;
                std::memcpy(&w, &other[i], 8);
                h = (h ^ w) * 1099511628211ull;
                h ^= h >> 32;
            }
            for (; i < other.size(); ++i) h = (h ^ static_cast<unsigned char>(other[i])) * 1099511628211ull;
            std::memcpy(&other[24], &h, 8);
        }
        refused(b.what, other);
    }
    refused("cut short", {file.begin(), file.begin() + 40});
    refused("empty", {});
    const std::string build = app_build();
    set_app_build("another");
    const Run newer = run();
    set_app_build(build.c_str());
    CHECK(newer.ok && (newer.kept < newer.made || !says));

    // With a salt the shaders are others and draw the same, and the file stays as it is.
    write(place(), file);
    config_set("gfx", "own_spirv_salt", "test");
    const Run salted = run();
    config_set("gfx", "own_spirv_salt", "");
    CHECK(salted.ok && salted.px == first.px);
    CHECK(salted.kept < salted.made || !says);
    CHECK(bytes(place()) == file);
    std::filesystem::remove(place(), ec);
}

// No memory for the copy that is written: the saving thread goes on, and it is written later.
NXTEST(a_save_without_memory) {
    std::error_code ec;
    std::filesystem::remove(place(), ec);
    Rig r;
    REQUIRE(r.device());
    own::open_pipelines(*r.dev, place().string());
    REQUIRE(r.own.init(*r.dev) && own::pipelines_fresh());
    g_denied = "the file";
    for (const bool throws : {true, false}) {
        g_throws = throws;
        for (int i = 0; i < 2; ++i) CHECK(!own::save_pipelines());
        g_throws = false;
        CHECK(own::pipelines_fresh());
        CHECK(!std::filesystem::exists(place()));
    }
    g_denied.clear();
    CHECK(own::save_pipelines());
    CHECK(!own::pipelines_fresh());
    CHECK(bytes(place()).size() > 4096);
    std::filesystem::remove(place(), ec);
}

// The driver refuses what is kept: a cache without it, and the file is written anew.
NXTEST(the_driver_refuses_the_file) {
    std::error_code ec;
    std::filesystem::remove(place(), ec);
    REQUIRE(run().ok);
    const std::vector<char> file = bytes(place());
    {
        Rig r;
        REQUIRE(r.device());
        g_denied = "the kept pipelines";
        g_result = VK_ERROR_UNKNOWN;
        own::open_pipelines(*r.dev, place().string());
        CHECK_EQ(g_asked["the kept pipelines"], 1);
        CHECK(own::pipelines_open());
        g_denied.clear();
        std::filesystem::remove(place(), ec);
        REQUIRE(r.own.init(*r.dev) && r.frame(wall()));
        CHECK(own::save_pipelines());
        CHECK(bytes(place()).size() > file.size() / 2);
    }
    std::filesystem::remove(place(), ec);
}

// A file that cannot be written: it is not tried again and again, and the end tries it once more.
NXTEST(a_file_that_cannot_be_written) {
    std::error_code ec;
    const std::filesystem::path folder = place().string() + "_folder", file = folder / "p.bin";
    std::filesystem::remove(file, ec);
    std::filesystem::remove(folder, ec);
    {
        Rig r;
        REQUIRE(r.device());
        own::open_pipelines(*r.dev, file.string());
        REQUIRE(r.own.init(*r.dev) && own::pipelines_fresh());
        CHECK(!own::save_pipelines() && own::pipelines_fresh());
        REQUIRE(std::filesystem::create_directory(folder, ec));
        CHECK(!own::save_pipelines() && own::pipelines_fresh());   // too soon
        CHECK(!std::filesystem::exists(file));
        CHECK(own::save_pipelines(true));
        CHECK(!own::pipelines_fresh() && bytes(file).size() > 4096);
        CHECK(!own::save_pipelines(true));                           // nothing new
    }
    std::filesystem::remove(file, ec);
    std::filesystem::remove(folder, ec);
}

#if defined(_WIN32)
// Another program holds the file at our start, a virus scanner for instance. Every pipeline is made once more in that session, not again and again, the
// picture is the same, and once the file is free it is written.
NXTEST(somebody_holds_the_file) {
    std::error_code ec;
    std::filesystem::remove(place(), ec);
    const Run first = run();
    REQUIRE(first.ok);
    const bool says = first.kept < first.made;
    const std::vector<char> file = bytes(place());
    REQUIRE(file.size() > 4096);
    const HANDLE held = CreateFileW(place().c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    REQUIRE(held != INVALID_HANDLE_VALUE);
    const Run whole = run();                  // for all of its session: its end cannot write either
    CHECK(whole.ok && whole.px == first.px);
    CHECK(whole.kept < whole.made || !says);
    {
        Rig r;
        if (!r.device()) { CloseHandle(held); REQUIRE(false); }
        own::open_pipelines(*r.dev, place().string());
        Pixels px;
        CHECK(r.own.init(*r.dev) && r.frame(wall()) && r.frame(wall(), &px) && r.frame(wall()));
        CHECK(px == first.px);
        const uint32_t made = own::pipeline_counts().made;
        for (int i = 0; i < 5; ++i) CHECK(r.frame(wall()));
        CHECK_EQ(own::pipeline_counts().made, made);
        CHECK(!own::save_pipelines() && own::pipelines_fresh());
        CloseHandle(held);
        CHECK(bytes(place()) == file);        // the old one is whole
        CHECK(own::save_pipelines(true) && !own::pipelines_fresh());
    }
    const Run after = run();
    CHECK(after.ok && after.px == first.px);
    CHECK_EQ(after.kept, after.made);
    std::filesystem::remove(place(), ec);
}
#endif

// The setting for reports of a lost card: every pipeline is made with it as well, and the picture is the same.
NXTEST(robust_reads) {
    Pixels usual, robust;
    for (const bool on : {false, true}) {
        config_set("gfx", "own_robust_reads", on ? "true" : "false");
        {
            Rig r;
            REQUIRE(r.device() && r.own.init(*r.dev));
            const own::FrameScene scene = wall();
            REQUIRE(r.frame(scene) && r.frame(scene, on ? &robust : &usual));
            CHECK_EQ(r.own.stats().dropped, 0u);
        }
        config_set("gfx", "own_robust_reads", "false");
    }
    CHECK(!usual.empty() && robust == usual);
}

// The file of the game's pipelines is not ours to write, however it is named, and one that is far too large is not read.
NXTEST(not_the_games_file) {
    std::error_code ec;
    const std::vector<char> theirs(5000, 't');
    write(place(), theirs);
    CHECK(nvn::be::gpu::pipeline_file_read(place().string(), 4999).empty());
    CHECK(nvn::be::gpu::pipeline_file_read(place().string(), 5000) == theirs);
    config_set("nvn", "pipeline_cache", (place().parent_path() / "." / place().filename()).string().c_str());
    {
        Rig r;
        REQUIRE(r.device());
        own::open_pipelines(*r.dev, place().string());
        REQUIRE(r.own.init(*r.dev) && r.frame(wall()));
        CHECK(own::pipelines_open() && !own::pipelines_fresh());
    }
    config_set("nvn", "pipeline_cache", "pipeline_cache.bin");
    CHECK(bytes(place()) == theirs);
    std::filesystem::remove(place(), ec);
}

// Several programs in one folder: none takes the file of another away or stops it, and what one left behind goes at the next start.
NXTEST(others_write_it_too) {
    namespace be = nvn::be::gpu;
    const std::string file = place().string();
    const std::vector<char> one(5000, 'a'), two(6000, 'b');
    const auto beside = [&] {
        size_t n = 0;
        for (const auto& e : std::filesystem::directory_iterator(place().parent_path())) {
            const std::wstring name = e.path().filename().wstring();
            n += name.starts_with(place().filename().wstring()) && name.ends_with(L".tmp");
        }
        return n;
    };
    const std::filesystem::path theirs = file + ".tmp", left = file + ".1.tmp", now = file + ".2.tmp";
    write(place(), one);
    {
        std::ofstream other(theirs, std::ios::binary);
        CHECK(be::pipeline_file_write(file, two));
        CHECK(bytes(place()) == two);
    }
    std::filesystem::remove(theirs);
    {
        const std::ifstream reads(place(), std::ios::binary);         // Windows refuses to put another in its place
        CHECK(!be::pipeline_file_write(file, one));
    }
    CHECK(bytes(place()) == two);
    CHECK_EQ(beside(), size_t{0});
    write(left, one);
    write(now, one);
    std::filesystem::last_write_time(left, std::filesystem::file_time_type::clock::now() - std::chrono::hours(1));
    CHECK(be::pipeline_file_read(file) == two);
    CHECK(!std::filesystem::exists(left));
    CHECK(std::filesystem::exists(now));
    std::filesystem::remove(now);
    std::filesystem::remove(place());
}

NXTEST(cache_cleanup_only_removes_old_temporary_files_of_this_cache) {
    namespace fs = std::filesystem;
    const std::string file = place().string();
    const fs::path legacy = file + ".tmp", numbered = file + ".123.tmp", folder = file + ".4.tmp";
    const fs::path other = file + ".backup.tmp", mixed = file + ".12a.tmp", empty = file + "..tmp";
    const auto old = fs::file_time_type::clock::now() - std::chrono::hours(1);
    REQUIRE(fs::create_directory(folder));
    fs::last_write_time(folder, old);
    for (const auto& path : {legacy, numbered, other, mixed, empty}) {
        write(path, {'x'});
        fs::last_write_time(path, old);
    }
    nvn::be::gpu::pipeline_file_read(file);
    CHECK(!fs::exists(legacy));
    CHECK(!fs::exists(numbered));
    CHECK(fs::is_directory(folder));
    for (const auto& path : {other, mixed, empty}) CHECK(bytes(path) == std::vector<char>{'x'});
    for (const auto& path : {legacy, numbered, other, mixed, empty, folder}) fs::remove(path);
}

namespace {
struct OneStep {                              // for the solid things: then the wall needs "the world"
    OneStep() { config_set("gfx", "own_world_depth_first", "false"); }
    ~OneStep() { config_set("gfx", "own_world_depth_first", "true"); }
};
}  // namespace

// Without memory for the pipeline of the wall there is no picture of ours for a while, and then there is. Any other failure is for good, and it is asked for
// once. A picture that does not need it is shown all the time.
NXTEST(no_memory_is_not_for_good) {
    const OneStep one;
    for (const bool memory : {true, false}) {
        Rig r;
        REQUIRE(r.device() && r.own.init(*r.dev));
        const own::FrameScene scene = wall();
        g_denied = "the world";
        g_result = memory ? VK_ERROR_OUT_OF_HOST_MEMORY : VK_ERROR_UNKNOWN;
        CHECK(!r.frame(scene) && !r.frame(scene));
        CHECK_EQ(g_asked["the world"], 1);
        g_denied.clear();
        CHECK(r.frame(dotted(scene)));
        for (uint64_t i = 3; i < own::kPipelineRetry; ++i) CHECK(!r.frame(scene));
        CHECK_EQ(g_asked["the world"], 1);
        for (int i = 0; i < 4; ++i) (void)r.frame(scene);
        CHECK_EQ(r.frame(scene), memory);
        CHECK_EQ(g_asked["the world"], memory ? 2 : 1);
        CHECK(r.frame(dotted(scene)));
        CHECK(!own::pipelines_short());
        CHECK(!own::part_unavailable("world"));
    }
}

// What is thrown is a lack of memory only where it says so. Else "it is tried again" would be told of something that stays.
NXTEST(which_exceptions_are_for_memory) {
    const auto is = [](const std::exception& e) {
        own::pipelines_again();
        const bool memory = own::no_memory(e);
        CHECK_EQ(own::pipelines_short(), memory);
        return memory;
    };
    CHECK(is(std::bad_alloc()));
    CHECK(is(std::system_error(std::make_error_code(std::errc::resource_unavailable_try_again))));   // no thread
    CHECK(is(std::system_error(std::make_error_code(std::errc::not_enough_memory))));
    CHECK(!is(std::system_error(std::make_error_code(std::errc::permission_denied))));
    CHECK(!is(std::runtime_error("something else")));
    CHECK(own::last_not_made().empty() && !own::last_not_made().shader);
    CHECK(own::not_made("a sampler", VK_ERROR_OUT_OF_DEVICE_MEMORY) && own::pipelines_short());
    CHECK_EQ(std::string(own::last_not_made().text), "a sampler (VkResult -2)");
    CHECK(!own::not_made("a shader", VK_ERROR_UNKNOWN, true) && own::last_not_made().shader);
    CHECK(own::not_made("a shader", VK_ERROR_OUT_OF_HOST_MEMORY, true) && !own::last_not_made().shader);   // the last one counts, not one before it
    own::pipelines_again();
    CHECK(own::last_not_made().empty() && !own::pipelines_short());
}

// What tells our own smoothing of running light is no reason to be without particles. For lack of memory the renderer starts later, three times, and then without it.
NXTEST(particles_without_their_way) {
    Rig r;
    REQUIRE(r.device());
    g_denied = "particles that run";
    g_result = VK_ERROR_UNKNOWN;
    REQUIRE(r.own.init(*r.dev));
    if (!r.dev->features().dual_src_blend) return;
    CHECK_EQ(g_asked["particles that run"], 2);        // one more for those that only shine
    CHECK(!own::part_unavailable("particles"));
    CHECK(r.frame(wall()) && r.frame(wall()));
    r.dev->wait_idle();
    r.own.shutdown();
    g_result = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    for (int i = 0; i < 3; ++i) CHECK(!r.own.init(*r.dev) && own::pipelines_short());
    REQUIRE(r.own.init(*r.dev));
    CHECK(!own::part_unavailable("particles") && !own::pipelines_short());
    CHECK(r.frame(wall()) && r.frame(wall()));
}

// As long as there still is no memory the wait is twice as long each time, and after it is over it is short again.
NXTEST(the_wait_grows) {
    const OneStep one;
    Rig r;
    REQUIRE(r.device() && r.own.init(*r.dev));
    const own::FrameScene scene = wall();
    g_result = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    g_denied = "the world";
    const auto until_asked = [&](int times) {
        int n = 0;
        for (; n < 3000 && g_asked["the world"] < times; ++n) (void)r.frame(scene);
        return n;
    };
    CHECK_EQ(until_asked(1), 1);
    const int first = until_asked(2), second = until_asked(3);
    CHECK(first >= 299 && first <= 302);
    CHECK(second >= 599 && second <= 602);
    g_denied.clear();
    const int third = until_asked(4);
    CHECK(third >= 1199 && third <= 1202);
    CHECK(r.frame(scene) && !own::pipelines_short());
}

// The solid things cannot write the surface images: they are drawn without them in the same picture, and surfaces come back when it was only the memory.
NXTEST(surfaces_come_back) {
    const OneStep one;
    for (const bool memory : {true, false}) {
        Rig r;
        REQUIRE(r.device() && r.own.init(*r.dev));
        const own::FrameScene scene = wall(true);
        Pixels without;
        g_denied = "the world, with surfaces";
        g_result = memory ? VK_ERROR_OUT_OF_DEVICE_MEMORY : VK_ERROR_UNKNOWN;
        REQUIRE(r.frame(scene) && r.frame(scene, &without) && r.frame(scene));
        CHECK(without[(size_t{kH / 2} * kW + kW / 2) * 4] != without[0]);   // the wall is there
        CHECK_EQ(own::part_unavailable("surfaces"), !memory);
        const int before = g_asked["the world, with surfaces"];
        g_denied.clear();
        for (uint64_t i = 0; i < own::kPipelineRetry + 2; ++i) REQUIRE(r.frame(scene));
        CHECK_EQ(g_asked["the world, with surfaces"], before + memory);
        CHECK_EQ(own::part_unavailable("surfaces"), !memory);
    }
}

// The pipelines for marks on the ground are remembered beside the plain ones: a failure for lack of memory is forgotten there too.
NXTEST(marks_come_back) {
    for (const bool memory : {true, false}) {
        Rig r;
        REQUIRE(r.device() && r.own.init(*r.dev));
        const own::FrameScene scene = wall();
        g_denied = "the world, with marks";
        g_result = memory ? VK_ERROR_OUT_OF_DEVICE_MEMORY : VK_ERROR_UNKNOWN;
        for (int i = 0; i < 4; ++i) REQUIRE(r.frame(scene));
        CHECK_EQ(g_asked["the world, with marks"], 2);   // with and without the surface images
        g_denied.clear();
        for (uint64_t i = 0; i < own::kPipelineRetry + 4; ++i) REQUIRE(r.frame(scene));
        CHECK_EQ(g_asked["the world, with marks"], memory ? 4 : 2);
        CHECK(!own::pipelines_short());
    }
}

// Something first seen while the surfaces are away can carry marks once they are back.
NXTEST(marks_on_what_came_meanwhile) {
    const OneStep one;
    Rig r;
    REQUIRE(r.device() && r.own.init(*r.dev));
    g_denied = "the world, with surfaces";
    g_result = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    REQUIRE(r.frame(wall(true)) && r.frame(wall(true)));
    const own::FrameScene later = wall(true);
    std::const_pointer_cast<own::Scene>(later.world)->draws[0].geometry.normal = {};   // another pipeline
    REQUIRE(r.frame(later) && r.frame(later));
    const int before = g_asked["the world, with marks"];
    g_denied.clear();
    for (uint64_t i = 0; i < own::kPipelineRetry + 6; ++i) REQUIRE(r.frame(later));
    CHECK_EQ(g_asked["the world, with marks"], before + 2);
}

// The second of the two steps cannot be made: the wall is drawn in one, in the same picture, and in two again when it was only the memory.
NXTEST(one_step_for_two) {
    const own::FrameScene scene = wall();
    Pixels right;
    {
        Rig r;
        REQUIRE(r.device() && r.own.init(*r.dev));
        REQUIRE(r.frame(scene) && r.frame(scene, &right) && r.frame(scene));
        CHECK_EQ(g_asked["the world"], 0);
    }
    for (const bool memory : {true, false}) {
        Rig r;
        REQUIRE(r.device() && r.own.init(*r.dev));
        Pixels px;
        g_denied = "the world, after its depth";
        g_result = memory ? VK_ERROR_OUT_OF_DEVICE_MEMORY : VK_ERROR_UNKNOWN;
        REQUIRE(r.frame(scene) && r.frame(scene, &px) && r.frame(scene));
        CHECK(px == right);
        CHECK_EQ(g_asked["the world"], 1);
        g_denied.clear();
        for (uint64_t i = 0; i < own::kPipelineRetry + 2; ++i) REQUIRE(r.frame(scene));
        REQUIRE(r.frame(scene, &px) && r.frame(scene));
        CHECK(px == right);
        CHECK_EQ(g_asked["the world, after its depth"], memory ? 2 : 1);
    }
}

// Two steps for the solid things: the depth of those without holes needs no fragment shader, and that is what makes them quick.
NXTEST(depth_without_a_shader) {
    for (const bool twice : {false, true}) {
        config_set("gfx", "own_world_depth_first", twice ? "true" : "false");
        Rig r;
        const bool started = r.device() && r.own.init(*r.dev);
        config_set("gfx", "own_world_depth_first", "true");
        REQUIRE(started);
        const own::FrameScene scene = wall();
        REQUIRE(r.frame(scene) && r.frame(scene));
        const int solid = twice ? 2 : 0;            // for a pass with the surface images and for one without
        CHECK_EQ(g_asked["the world, depth"], solid);
        CHECK_EQ(g_asked["the world, after its depth"], twice ? 1 : 0);
        CHECK_EQ(g_asked["the world"], twice ? 0 : 1);
        CHECK_EQ(g_asked["the world, depth, holes"], 0);
        const own::FrameScene dots = dotted(scene);
        REQUIRE(r.frame(dots) && r.frame(dots));
        CHECK_EQ(g_asked["the world, depth"], solid);
        CHECK_EQ(g_asked["the world, depth, holes"], 2);   // always in two steps
    }
}

// A part that draws things of the scene cannot start: then ours does not, and the game's picture stays. The cover alone is left out, as the game draws those
// battles then.
NXTEST(a_part_that_cannot_start) {
    Rig r;
    REQUIRE(r.device());
    g_result = VK_ERROR_UNKNOWN;
    for (const char* part : {"crowd", "sky", "the clouds", "particles"}) {
        g_denied = part;
        g_asked.clear();
        CHECK(!r.own.init(*r.dev));
        CHECK_EQ(g_asked[part], 1);
        CHECK(!own::pipelines_short());       // and nobody tries it again
    }
    g_denied = "hidden ground";
    REQUIRE(r.own.init(*r.dev));
    CHECK(own::part_unavailable("cover") && !own::part_unavailable("crowd") && !own::part_unavailable("effects") && !own::part_unavailable("particles"));
    g_denied.clear();
    CHECK(r.frame(wall()) && r.frame(wall()));
}

// The start itself: with something missing it would be missing for good, so it is all made later. If there never is memory, it starts with what there is.
NXTEST(a_start_without_memory) {
    Rig r;
    REQUIRE(r.device());
    g_result = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    for (const char* part : {"crowd", "dark corners", "sharpening"}) {
        g_denied = part;
        CHECK(!r.own.init(*r.dev));
        CHECK(own::pipelines_short());        // so nvn_own.cpp tries again
        CHECK(!own::part_unavailable("crowd") && !own::part_unavailable("surfaces"));
    }
    g_denied = "hidden ground";
    REQUIRE(r.own.init(*r.dev));              // the fourth time
    CHECK(own::part_unavailable("cover") && !own::part_unavailable("surfaces"));
    CHECK(!own::pipelines_short());
    g_denied.clear();
    CHECK(r.frame(wall()) && r.frame(wall()));
}

// Something throws while the driver makes a pipeline: the shader that only this one needs does not outlive the device, and nothing seems to be compiled for good.
NXTEST(a_start_that_throws) {
    Rig r;
    REQUIRE(r.device());
    struct Reset {
        PFN_vkCreateComputePipelines real = vkCreateComputePipelines;
        ~Reset() { g_throws = false, vkCreateComputePipelines = real; }
    } reset;
    const int64_t shaders = vk_gauge_shader_modules().get();
    const int compiling = nvn::be::gpu::compiles_in_flight().load();
    g_throws = true;
    for (const char* name : {"particles, floor", "the clouds", "the bounds of the sun's maps", "light that runs, for the upscalers", "light that runs and the colour, for the upscalers",
                             "the light at the target", "the sky's light cubes"}) {
        g_denied = name;
        g_asked.clear();
        CHECK_MSG(!r.own.init(*r.dev), name);
        CHECK_MSG(g_asked[name] == 1, name);
        CHECK_MSG(vk_gauge_shader_modules().get() == shaders, name);
    }
    g_throws = false;
    g_denied.clear();
    vkCreateComputePipelines = [](VkDevice, VkPipelineCache, uint32_t, const VkComputePipelineCreateInfo*, const VkAllocationCallbacks*, VkPipeline*) -> VkResult { throw std::bad_alloc(); };
    CHECK(!r.own.init(*r.dev));
    CHECK_EQ(vk_gauge_shader_modules().get(), shaders);
    CHECK_EQ(nvn::be::gpu::compiles_in_flight().load(), compiling);
    vkCreateComputePipelines = reset.real;
    REQUIRE(r.own.init(*r.dev));
    CHECK(r.frame(wall()) && r.frame(wall()));
}

namespace {
// The wall with a small one in front of it, whose shadow lies on it.
own::FrameScene shaded() {
    own::FrameScene f = wall(true);
    auto e = std::make_shared<own::Effects>(*f.effects);
    e->time_back.wash = 0;                       // it only asks for the people mask, and hides nothing
    f.effects = std::move(e);
    auto s = std::make_shared<own::Scene>(*f.world);
    own::Instance i = s->instances.front();
    i.world[0] = i.world[5] = 1.5f;
    i.world[3] = 1;
    i.world[11] = -8;
    s->instances.push_back(i);
    s->draws.push_back(s->draws.front());
    s->draws.back().first_instance = 1;
    f.world = std::move(s);
    auto l = std::make_shared<own::Light>();
    l->sun_direction[0] = l->sun_direction[2] = 0.70710678f;
    l->sun_direction[1] = 0;
    f.light = std::move(l);
    return f;
}
// Frames until there is one. -1: never.
int until(Rig& r, const own::FrameScene& scene) {
    const auto t0 = std::chrono::steady_clock::now();
    for (int n = 0; std::chrono::steady_clock::now() - t0 < std::chrono::seconds(60); ++n) {
        if (r.frame(scene)) return n;
        if (!r.own.waits()) return -1;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return -1;
}
int asked_for(const char* name) {
    const std::lock_guard lk(g_asked_mutex);
    return g_asked[name];
}
}  // namespace

namespace {
// Which bodies the pipelines that the driver gets are for: the number that own::PipelineDesc::figure gives to the fragment program.
class Figures {
public:
    Figures() {
        const std::lock_guard lk(mutex);
        seen.clear();
        real = std::exchange(vkCreateGraphicsPipelines, look);
    }
    ~Figures() { vkCreateGraphicsPipelines = real; }     // after the last order
    std::map<uint32_t, int> all() const {
        const std::lock_guard lk(mutex);
        return seen;
    }

private:
    static VKAPI_ATTR VkResult VKAPI_CALL look(VkDevice d, VkPipelineCache cache, uint32_t count, const VkGraphicsPipelineCreateInfo* infos, const VkAllocationCallbacks* a, VkPipeline* out) {
        for (uint32_t i = 0; i < count; ++i)
            for (uint32_t s = 0; s < infos[i].stageCount; ++s) {
                const VkPipelineShaderStageCreateInfo& stage = infos[i].pStages[s];
                const VkSpecializationInfo* special = stage.stage == VK_SHADER_STAGE_FRAGMENT_BIT ? stage.pSpecializationInfo : nullptr;
                for (uint32_t k = 0; special && k < special->mapEntryCount; ++k) {
                    if (special->pMapEntries[k].constantID != 4) continue;
                    uint32_t figure;
                    std::memcpy(&figure, static_cast<const char*>(special->pData) + special->pMapEntries[k].offset, sizeof figure);
                    const std::lock_guard lk(mutex);
                    ++seen[figure];
                }
            }
        return real(d, cache, count, infos, a, out);
    }
    static inline PFN_vkCreateGraphicsPipelines real = nullptr;
    static inline std::map<uint32_t, int> seen;
    static inline std::mutex mutex;
};
}  // namespace

// With threads of ours nobody who draws makes a pipeline or waits for one. What comes out in the end is the same picture, with all the shadows.
NXTEST(others_make_them) {
    own::FrameScene strip = shaded();
    {
        auto s = std::make_shared<own::Scene>(*strip.world);
        for (own::Draw& d : s->draws) d.geometry.strip = true;
        strip.world = std::move(s);
    }
    Pixels right[2];
    {
        Rig r;
        REQUIRE(r.device() && r.own.init(*r.dev));
        for (int k = 0; k < 2; ++k)
            for (int i = 0; i < 6; ++i) REQUIRE(r.frame(k ? strip : shaded(), &right[k]));
        Pixels bright;
        own::FrameScene without = shaded();
        auto l = std::make_shared<own::Light>(*without.light);
        l->shadow_strength = 0;
        without.light = std::move(l);
        for (int i = 0; i < 6; ++i) REQUIRE(r.frame(without, &bright));
        CHECK(bright != right[0]);
    }
    Rig r;
    REQUIRE(r.device() && own::start_orders(2) && r.own.init(*r.dev));
    for (int k = 0; k < 2; ++k) {
        const own::FrameScene scene = k ? strip : shaded();
        for (int i = 0; i < 20000 && own::order_counts().open; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));   // the rare kinds, ordered once ours is up
        CHECK_EQ(own::order_counts().open, 0u);
        const int before = asked_for("the world, after its depth, with surfaces");
        g_hold = true;
        for (int i = 0; i < 5; ++i) {
            CHECK(!r.frame(scene));              // it would hang if anybody waited
            CHECK(r.own.waits() && r.own.kept());
        }
        CHECK_EQ(asked_for("the world, after its depth, with surfaces"), before);
        CHECK(!own::part_unavailable("surfaces"));
        g_hold = false;
        CHECK(until(r, scene) >= 0);
        CHECK(!r.own.waits() && !own::orders_waiting());
        Pixels px;
        for (int i = 0; i < 5; ++i) REQUIRE(r.frame(scene, &px));
        CHECK(px == right[k]);
        CHECK_EQ(asked_for("the world, after its depth, with surfaces"), before + 1);
    }
    CHECK(own::order_counts().made > 4);
}

// The programs for materials with one layer and for common ones only save time. No picture waits for them, none is missed where they cannot be made, and
// the change over to them, once the driver has made them, is not seen.
NXTEST(nobody_needs_one_layer) {
    for (const bool layers : {false, true}) {
        const std::string name = layers ? "the world, common" : "the world, one layer";
        Pixels right, px;
        own::FrameScene scene = shaded();
        {
            auto s = std::make_shared<own::Scene>(*scene.world);
            s->materials.emplace_back();             // what has none is drawn by the one for all
            if (layers) s->materials.back().glow[0] = 1;   // not seen without a colour texture
            for (own::Instance& i : s->instances) i.material_index = 0;
            scene.world = std::move(s);
        }
        {
            Rig r;
            REQUIRE(r.device() && r.own.init(*r.dev));
            for (int i = 0; i < 6; ++i) REQUIRE(r.frame(scene, &right));
            CHECK(asked_for(name.c_str()) > 0);
        }
        for (const VkResult failure : {VK_ERROR_UNKNOWN, VK_ERROR_OUT_OF_DEVICE_MEMORY}) {
            Rig r;
            REQUIRE(r.device() && r.own.init(*r.dev));
            g_denied = name;
            g_result = failure;
            for (int i = 0; i < 6; ++i) REQUIRE(r.frame(scene, &px));
            CHECK(asked_for(name.c_str()) > 0);
            CHECK(px == right);
            CHECK(!own::part_unavailable("world"));
        }
        Rig r;
        REQUIRE(r.device());
        g_held = name;
        g_hold = true;
        REQUIRE(own::start_orders(4) && r.own.init(*r.dev));
        REQUIRE(until(r, scene) >= 0);
        for (int i = 0; i < 6; ++i) REQUIRE(r.frame(scene, &px));
        CHECK_EQ(asked_for(name.c_str()), 0);   // still with the driver
        CHECK(own::order_counts().open > 0);
        CHECK(px == right);
        g_hold = false;
        for (int i = 0; i < 20000 && own::order_counts().open; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        CHECK(asked_for(name.c_str()) > 0);
        for (int i = 0; i < 6; ++i) REQUIRE(r.frame(scene, &px));
        CHECK(px == right);
    }
}

// The same for the program of people without the looks that few have.
NXTEST(nobody_needs_common_people) {
    const char* const name = "people, common, with surfaces";
    own::FrameScene scene = shaded();
    {
        auto people = std::make_shared<own::Characters>();
        own::CharacterMesh m;
        m.skin.geometry = scene.world->draws[0].geometry;
        m.pose = {0, 1};
        m.material_index = 0;
        people->meshes.push_back(m);
        people->bones = {{{{3, 0, 0, 3.5f}, {0, 3, 0, 0}, {0, 0, 1, -8}}}};     // beside what else there is
        people->materials.emplace_back();
        people->colors.emplace_back().kind = own::CharacterColors::Kind::Skin;
        scene.characters = std::move(people);
    }
    Pixels right, px, empty;
    {
        Rig r;
        REQUIRE(r.device() && r.own.init(*r.dev));
        for (int i = 0; i < 6; ++i) REQUIRE(r.frame(shaded(), &empty));
        g_denied = name;                         // so the one for all draws them
        g_result = VK_ERROR_UNKNOWN;
        for (int i = 0; i < 6; ++i) REQUIRE(r.frame(scene, &right));
        CHECK_EQ(asked_for(name), 1);            // and not in every frame
        CHECK_EQ(r.own.stats().common_people, 0u);
        CHECK(right != empty);
    }
    {
        Rig r;
        REQUIRE(r.device() && r.own.init(*r.dev));
        g_denied = name;
        g_result = VK_ERROR_OUT_OF_DEVICE_MEMORY;
        for (int i = 0; i < 6; ++i) REQUIRE(r.frame(scene, &px));
        CHECK_EQ(asked_for(name), 1);
        CHECK_EQ(r.own.stats().common_people, 0u);
        CHECK(px == right);
        CHECK(!own::part_unavailable("characters"));
    }
    // The second time nothing can write the surface images, so all go without. Then there is a small program for that.
    for (const char* held : {name, "people, common"}) {
        Rig r;
        REQUIRE(r.device());
        g_held = held;
        g_hold = true;
        if (held != name) g_denied = "people, with surfaces", g_result = VK_ERROR_UNKNOWN;
        REQUIRE(own::start_orders(4) && r.own.init(*r.dev));
        REQUIRE(until(r, scene) >= 0);
        for (int i = 0; i < 6; ++i) REQUIRE(r.frame(scene, &px));
        if (held != name) right = px;            // still by the one for all
        CHECK_EQ(asked_for(held), 0);            // still with the driver
        CHECK(own::order_counts().open > 0);
        CHECK_EQ(r.own.stats().common_people, 0u);
        CHECK(px == right && px != empty);
        g_hold = false;
        for (int i = 0; i < 20000 && own::order_counts().open; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        CHECK(asked_for(held) > 0);
        for (int i = 0; i < 6; ++i) {
            REQUIRE(r.frame(scene, &px));
            CHECK(px == right);
        }
        CHECK_EQ(r.own.stats().common_people, 1u);
    }
}

// While the driver makes one, the crash report can name it.
NXTEST(a_crash_names_the_pipeline) {
    static std::atomic<int> right, wrong;
    right = wrong = 0;
    own::locked_cache_for_test = [](const char* name) { ++(diag_at_text(GetCurrentThreadId()).find(std::string("] ") + name + " (this thread)\n") != std::string::npos ? right : wrong); };
    {
        Rig r;
        REQUIRE(r.device());
        own::open_pipelines(*r.dev, "");
        REQUIRE(own::start_orders(2) && r.own.init(*r.dev));
        CHECK(until(r, wall()) >= 0);
    }
    own::locked_cache_for_test = nullptr;
    CHECK(right > 10);
    CHECK_EQ(wrong.load(), 0);
    CHECK(diag_at_text(0).empty());
}

// One that fails is missing as ever, and for lack of memory it is made again after a while.
NXTEST(others_fail) {
    const OneStep one;
    for (const bool memory : {true, false}) {
        Rig r;
        REQUIRE(r.device() && own::start_orders(2) && r.own.init(*r.dev));
        const own::FrameScene scene = wall();
        g_denied = "the world";
        g_result = memory ? VK_ERROR_OUT_OF_HOST_MEMORY : VK_ERROR_UNKNOWN;
        CHECK_EQ(until(r, scene), -1);           // no picture of ours without it
        CHECK_EQ(asked_for("the world"), 1);
        CHECK(until(r, dotted(scene)) >= 0);     // and one that does not need it is shown
        {
            const std::lock_guard lk(g_asked_mutex);
            g_denied.clear();
        }
        int shown = 0;
        for (uint64_t i = 0; i < own::kPipelineRetry + 4; ++i) shown += r.frame(scene);
        CHECK(memory || !shown);
        CHECK_EQ(until(r, scene) >= 0, memory);
        CHECK_EQ(asked_for("the world"), memory ? 2 : 1);
    }
}

// What most scenes need is made before the first one, and keeps nobody waiting.
NXTEST(the_usual_ones_come_first) {
    Rig r;
    REQUIRE(r.device() && own::start_orders(4) && r.own.init(*r.dev));
    r.own.ahead();
    CHECK(own::order_counts().open + own::order_counts().made > 6);
    CHECK(!own::orders_waiting());
    const auto t0 = std::chrono::steady_clock::now();
    while (own::order_counts().open && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(100)) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    CHECK_EQ(own::order_counts().open, 0u);
    for (const char* name : {"the world, depth", "the world, after its depth, with surfaces", "the world, holes, with surfaces", "the world, depth, holes", "the world, with marks", "people", "people, with surfaces",
                             "people, lines", "people, lines, with surfaces", "people, depth", "people, see-through", "people, see-through, lines", "bending scenery, with marks"})
        CHECK_MSG(asked_for(name) > 0, name);
    for (const char* name : {"water", "fog in a mesh", "a see-through picture", "motion of things", "motion behind a room", "marks on openings", "local contrast", "outlines behind things", "people, mask", "people, mask, see-through"})
        CHECK_MSG(asked_for(name) > 0, name);
    CHECK_EQ(asked_for("the world, with surfaces"), 0);   // nobody needs those of one step
    CHECK(!own::pipelines_short());
    // The rare ones, only after a picture: things moved by pictures, and the world without surfaces.
    CHECK_EQ(asked_for("the world, after its depth"), 0);
    CHECK_EQ(asked_for("the world, one layer") + asked_for("the world, one layer, with marks") + asked_for("the world, common") + asked_for("the world, common, with marks"), 0);
    CHECK_EQ(asked_for("people, common, with surfaces"), 0);
    CHECK_EQ(asked_for("the world, after its depth, with surfaces"), 1);
    const Figures figures;
    CHECK(until(r, shaded()) >= 0);
    while (own::order_counts().open && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(100)) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    CHECK_EQ(own::order_counts().open, 0u);
    CHECK(asked_for("the world, after its depth") >= 2);
    CHECK(asked_for("the world, one layer") >= 2);
    CHECK(asked_for("the world, one layer, with marks") >= 2);
    CHECK(asked_for("the world, common") >= 2);
    CHECK(asked_for("the world, common, with marks") >= 2);
    CHECK_EQ(asked_for("people, common, with surfaces"), 6);     // one for each kind of part
    auto bodies = figures.all();
    std::erase_if(bodies, [](const auto& f) { return f.first < 3; });          // those for everybody
    CHECK(bodies == (std::map<uint32_t, int>{{3, 1}, {4, 1}, {5, 1}, {6, 1}, {7, 1}, {8, 1}}));
    CHECK(asked_for("the world, after its depth, with surfaces") >= 2);
    CHECK_EQ(asked_for("the world") + asked_for("the world, with surfaces"), 0);
}

// One thread, so they come one by one: what takes long and everybody needs is in front.
NXTEST(the_long_ones_come_first) {
    Rig r;
    REQUIRE(r.device() && r.own.init(*r.dev) && own::start_orders(1));
    g_order.clear();
    own::pipeline_result_for_test = only_ask;
    r.own.ahead();
    const auto t0 = std::chrono::steady_clock::now();
    while (own::order_counts().open && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(20)) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    CHECK_EQ(own::order_counts().open, 0u);
    own::end_orders();
    own::pipeline_result_for_test = answer;
    size_t main = 0, small = g_order.size();
    for (size_t i = 0; i < g_order.size(); ++i) {
        const std::string& name = g_order[i];
        const bool long_one = name.starts_with("the world") || name.starts_with("bending") || (name.starts_with("people") && !name.starts_with("people, mask") && !name.starts_with("people, shadow"));
        if (long_one) main = i;
        else small = std::min(small, i);
    }
    const bool right = main > 6 && small == main + 1 && small < g_order.size();
    CHECK(right);
    for (size_t i = 0; !right && i < g_order.size(); ++i) std::printf("    %zu %s\n", i, g_order[i].c_str());
}

// Rare ones never hold every thread: a frame that needs another one has it made at once.
NXTEST(rare_ones_leave_a_thread) {
    std::atomic<bool> go{false};
    std::atomic<int> rare{0}, wanted{0};
    REQUIRE(own::start_orders(3));
    const auto ask = [&](const char* key, std::atomic<int>& n) {
        bool later = false;
        (void)own::order(VK_NULL_HANDLE, key, [&go, &n] {
            ++n;
            while (!go) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            return static_cast<VkPipeline>(VK_NULL_HANDLE);
        }, later);
    };
    const auto wait = [](const auto& done) {
        const auto t0 = std::chrono::steady_clock::now();
        while (!done() && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(20)) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return done();
    };
    {
        const own::OrderAhead ahead(own::Urgency::Rare);
        for (const char* key : {"r1", "r2", "r3", "r4"}) ask(key, rare);
    }
    CHECK(wait([&] { return rare == 2; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK_EQ(rare.load(), 2);
    ask("w", wanted);
    CHECK(wait([&] { return wanted == 1; }));
    go = true;
    CHECK(wait([] { return own::order_counts().open == 0; }));
    own::end_orders();
    // With one thread they are made all the same.
    REQUIRE(own::start_orders(1));
    {
        const own::OrderAhead ahead(own::Urgency::Rare);
        ask("r5", rare);
    }
    CHECK(wait([] { return own::order_counts().open == 0; }));
    own::end_orders();
}

// A rare one that waits for its turn is made at once when a frame needs it: the thread that was free of them wakes up for it.
NXTEST(a_rare_one_that_a_frame_needs) {
    std::atomic<bool> go{false};
    std::atomic<int> begun{0};
    REQUIRE(own::start_orders(2));
    const auto ask = [&](const char* key) {
        bool later = false;
        (void)own::order(VK_NULL_HANDLE, key, [&go, &begun] {
            ++begun;
            while (!go) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            return static_cast<VkPipeline>(VK_NULL_HANDLE);
        }, later);
    };
    const auto wait = [](const auto& done) {
        const auto t0 = std::chrono::steady_clock::now();
        while (!done() && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(20)) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return done();
    };
    {
        const own::OrderAhead ahead(own::Urgency::Rare);
        for (const char* key : {"r1", "r2"}) ask(key);
    }
    CHECK(wait([&] { return begun == 1; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK_EQ(begun.load(), 1);
    for (const char* key : {"r1", "r2"}) ask(key);      // one of them is in work
    CHECK(wait([&] { return begun == 2; }));
    go = true;
    CHECK(wait([] { return own::order_counts().open == 0; }));
    own::end_orders();
}

// What nobody waits for is not begun beside what a frame waits for, and is made after it.
NXTEST(a_frame_has_the_driver_to_itself) {
    std::atomic<bool> go{false};
    std::atomic<int> wanted{0}, others{0};
    REQUIRE(own::start_orders(3));
    const auto ask = [&](const char* key, std::atomic<int>& n) {
        bool later = false;
        (void)own::order(VK_NULL_HANDLE, key, [&go, &n] {
            ++n;
            while (!go) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            return static_cast<VkPipeline>(VK_NULL_HANDLE);
        }, later);
    };
    const auto wait = [](const auto& done) {
        const auto t0 = std::chrono::steady_clock::now();
        while (!done() && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(20)) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return done();
    };
    ask("w1", wanted);
    {
        const own::OrderAhead soon(own::Urgency::Soon);
        ask("s", others);
        const own::OrderAhead usual;
        ask("u", others);
    }
    ask("w2", wanted);
    CHECK(wait([&] { return wanted == 2; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK_EQ(others.load(), 0);
    own::orders_rest();                        // the scene has changed: no frame waits any more
    CHECK(wait([&] { return others == 1; }));  // the third thread
    go = true;
    CHECK(wait([] { return own::order_counts().open == 0; }));
    CHECK_EQ(others.load(), 2);
    ask("w3", wanted);
    CHECK(wait([] { return own::order_counts().open == 0; }));
    // One that was ordered ahead meanwhile is begun when a frame comes to need it, although every free thread sleeps.
    go = false;
    ask("w4", wanted);
    CHECK(wait([&] { return wanted == 4; }));
    {
        const own::OrderAhead soon(own::Urgency::Soon);
        ask("late", others);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK_EQ(others.load(), 2);
    ask("late", others);
    CHECK(wait([&] { return others == 3; }));
    go = true;
    CHECK(wait([] { return own::order_counts().open == 0; }));
    own::end_orders();
}

// The thread that makes what a frame waits for runs as fast as the game's usual threads, and never before them.
#if defined(_WIN32)
NXTEST(who_makes_what_a_frame_needs) {
    std::atomic<int> before{99}, during{99};
    std::atomic<bool> go{false};
    REQUIRE(own::start_orders(1));
    const auto ask = [&] {
        bool later = false;
        (void)own::order(VK_NULL_HANDLE, "p", [&] {
            before = GetThreadPriority(GetCurrentThread());
            while (!go) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            during = GetThreadPriority(GetCurrentThread());
            return static_cast<VkPipeline>(VK_NULL_HANDLE);
        }, later);
    };
    const auto wait = [](const std::atomic<int>& n) {
        const auto t0 = std::chrono::steady_clock::now();
        while (n == 99 && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(20)) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return n.load();
    };
    {
        const own::OrderAhead ahead;
        ask();
    }
    CHECK_EQ(wait(before), THREAD_PRIORITY_BELOW_NORMAL);
    ask();                                    // now a frame waits for it
    go = true;
    CHECK_EQ(wait(during), THREAD_PRIORITY_NORMAL);
    own::end_orders();
    // The only thread makes another one: that is in the way, so it is hurried too.
    before = during = 99;
    go = false;
    REQUIRE(own::start_orders(1));
    {
        const own::OrderAhead ahead;
        ask();
    }
    CHECK_EQ(wait(before), THREAD_PRIORITY_BELOW_NORMAL);
    bool later = false;
    (void)own::order(VK_NULL_HANDLE, "another", [] { return static_cast<VkPipeline>(VK_NULL_HANDLE); }, later);
    CHECK(later);
    go = true;
    CHECK_EQ(wait(during), THREAD_PRIORITY_NORMAL);
    own::end_orders();
}
#endif

// The start of ours asks whether there was memory for all it made. What the game lacks meanwhile, on its own thread, does not count.
NXTEST(whose_memory_was_short) {
    Rig r;
    REQUIRE(r.device());
    ImageDesc id;
    id.width = id.height = 4;
    id.format = VK_FORMAT_R8G8B8A8_UNORM;
    id.usage = VK_IMAGE_USAGE_SAMPLED_BIT;
    id.name = "a test's";
    allocation_result_for_test = [](const char*) { return VK_ERROR_OUT_OF_DEVICE_MEMORY; };
    Image none;
    const uint64_t before = r.dev->memory_refusals();
    std::thread([&] { CHECK(r.dev->create_image(id, &none) != VK_SUCCESS); }).join();
    CHECK_EQ(r.dev->memory_refusals(), before);
    CHECK(r.dev->create_image(id, &none) != VK_SUCCESS);
    CHECK_EQ(r.dev->memory_refusals(), before + 1);
    allocation_result_for_test = nullptr;
}

// While a scene waits for its pipelines another one that needs none of them is shown, all the time, and the eye sees it as it did before.
NXTEST(another_scene_while_one_waits) {
    own::FrameScene dim = shaded(), bright = shaded();
    const auto lit = [](own::FrameScene& f, float light, uint32_t starts) {
        auto l = std::make_shared<own::Light>(*f.light);
        for (float& v : l->sun_color) v *= light;
        for (float& v : l->sky_color) v *= light;
        f.light = std::move(l);
        auto e = std::make_shared<own::Effects>(*f.effects);
        e->exposure.brighter_speed = e->exposure.darker_speed = 0;     // the eye stays as it was
        e->exposure.starts = starts;
        f.effects = std::move(e);
    };
    lit(dim, 1, 1);
    lit(bright, 16, 1);
    own::FrameScene anew = bright;
    lit(anew, 1, 2);
    // The eye goes by its own clock: on a busy PC a real second between two pictures would start it anew.
    static std::chrono::steady_clock::time_point moment;
    moment = std::chrono::steady_clock::now();
    Rig r([] { return moment += std::chrono::milliseconds(16); });
    REQUIRE(r.device() && own::start_orders(2) && r.own.init(*r.dev));
    REQUIRE(until(r, dim) >= 0);
    const auto t0 = std::chrono::steady_clock::now();
    while (own::order_counts().open && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(100)) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    CHECK_EQ(own::order_counts().open, 0u);
    Pixels as_new, before, px;
    for (int i = 0; i < 6; ++i) REQUIRE(r.frame(anew, &as_new));
    for (int i = 0; i < 6; ++i) REQUIRE(r.frame(dim));
    for (int i = 0; i < 6; ++i) REQUIRE(r.frame(bright, &before));
    const size_t middle = (kH / 2 * kW + kW / 2) * 4;
    CHECK_MSG(before != as_new, std::to_string(before[middle]) + " " + std::to_string(as_new[middle]));
    own::FrameScene strip = bright;
    {
        auto s = std::make_shared<own::Scene>(*strip.world);
        for (own::Draw& d : s->draws) d.geometry.strip = true;
        strip.world = std::move(s);
    }
    // Tried while something else is waited for, it asks for the first that it lacks (the shadows') and goes no further: the rest is asked for afterwards.
    static std::atomic<bool> held;
    held = g_hold = true;                    // nothing is made meanwhile: else the next try would go one step further
    bool later = false;
    (void)own::order(VK_NULL_HANDLE, "another", [] { while (held) std::this_thread::sleep_for(std::chrono::milliseconds(1)); return static_cast<VkPipeline>(VK_NULL_HANDLE); }, later);
    CHECK(later && own::orders_waiting());
    for (const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(20); own::order_counts().open < 2 && std::chrono::steady_clock::now() < end;) {
        CHECK(!r.frame(strip));
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    const uint32_t first = own::order_counts().open;
    for (int i = 0; i < 100; ++i) {
        CHECK(!r.frame(strip));
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    CHECK(first >= 2 && own::order_counts().open == first);
    held = g_hold = false;
    for (const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(60); own::order_counts().open && std::chrono::steady_clock::now() < end;) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    CHECK_EQ(own::order_counts().open, 0u);
    for (int i = 0; i < 6; ++i) REQUIRE(r.frame(bright, &before));   // the eye was not disturbed, but the smoothing began anew
    g_hold = true;
    CHECK(!r.frame(strip));
    CHECK(r.own.waits());
    const auto since = std::chrono::steady_clock::now();
    while (!r.frame(bright, &px) && std::chrono::steady_clock::now() - since < std::chrono::seconds(20)) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    CHECK(!px.empty() && px == before);
    CHECK(own::order_counts().open > 0 && !own::orders_waiting());
    for (int i = 0; i < 10; ++i) CHECK(r.frame(bright));
    for (int i = 0; i < 300; ++i) {              // it still lacks them, also when it is tried again
        CHECK(!r.frame(strip));
        CHECK(r.own.waits());
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    CHECK(own::orders_waiting());
    g_hold = false;
    CHECK(until(r, strip) >= 0);
}

// Windows gives no thread: that is no reason to do without ours for good.
NXTEST(no_thread_for_them) {
    own::pipelines_again();
    own::no_threads_for_test = own::NoThreads::Orders;
    CHECK(!own::start_orders(2));
    own::no_threads_for_test = own::NoThreads::None;
    CHECK(own::pipelines_short() && !own::orders_on());
    own::pipelines_again();
}

// Why one failed is what its own thread was told, whatever the others say or forget meanwhile.
NXTEST(whose_pipeline_lacked_memory) {
    own::pipelines_again();
    REQUIRE(own::start_orders(1));
    int made = 0;
    const auto ask = [&](const char* key, bool memory) {   // whether it is made again
        for (int before = made;;) {
            bool later = false;
            (void)own::order(VK_NULL_HANDLE, key, [&made, memory] {
                ++made;
                if (memory) {
                    own::no_memory(VK_ERROR_OUT_OF_DEVICE_MEMORY);
                    own::pipelines_again();
                } else {
                    std::thread([] { own::no_memory(VK_ERROR_OUT_OF_DEVICE_MEMORY); }).join();
                }
                return static_cast<VkPipeline>(VK_NULL_HANDLE);
            }, later);
            const auto t0 = std::chrono::steady_clock::now();
            while (own::order_counts().open && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(20)) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            own::pipelines_again();
            if (!later || made > before + 1) return made > before + 1;
        }
    };
    CHECK(ask("mine", true));
    CHECK(!ask("theirs", false));
    own::end_orders();
}

// Those that differ only in how the vertices are read: the first one is made alone, the others after it and at the same time.
NXTEST(the_first_of_a_kind) {
    std::atomic<bool> go{false};
    std::atomic<int> begun{0}, done{0};
    REQUIRE(own::start_orders(3));
    const auto ask = [&](const char* key, bool& later) {
        (void)own::order(VK_NULL_HANDLE, key, [&] {
            ++begun;
            while (!go) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            ++done;
            return static_cast<VkPipeline>(VK_NULL_HANDLE);
        }, later, 1);
    };
    const auto wait = [](const std::atomic<int>& n, int until) {
        const auto t0 = std::chrono::steady_clock::now();
        while (n < until && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(20)) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return n.load();
    };
    bool later = false;
    for (const char* key : {"a1", "a2", "a3", "b1"}) ask(key, later);
    CHECK_EQ(wait(begun, 2), 2);                 // a1 and b1
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK_EQ(begun.load(), 2);
    go = true;
    CHECK_EQ(wait(done, 4), 4);
    for (const char* key : {"a1", "a2", "a3", "b1"}) {
        const auto t0 = std::chrono::steady_clock::now();
        do ask(key, later); while (later && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(20));
        CHECK(!later);
    }
    CHECK(!own::orders_waiting());
    // The question comes first, on this thread.
    const auto open = own::order_counts();
    const auto here = std::this_thread::get_id();
    bool asked = false;
    (void)own::order(VK_NULL_HANDLE, "c1", [] { return static_cast<VkPipeline>(VK_NULL_HANDLE); }, later, 1, [&] {
        asked = std::this_thread::get_id() == here;
        return static_cast<VkPipeline>(VK_NULL_HANDLE);
    });
    CHECK(asked && later);
    // What is ready at once is given out, never ordered. In advance nobody asks: this thread would wait for a gain that nobody sees.
    const auto fake = reinterpret_cast<VkPipeline>(uintptr_t{1});
    const auto before = own::order_counts();
    CHECK(own::order(VK_NULL_HANDLE, "c2", [] { return static_cast<VkPipeline>(VK_NULL_HANDLE); }, later, 1, [&] { return fake; }) == fake);
    CHECK(!later);
    const auto after = own::order_counts();       // once: "c1" may be made between two looks
    CHECK_EQ(after.made + after.open, before.made + before.open);
    {
        const own::OrderAhead ahead;
        asked = false;
        CHECK(own::order(VK_NULL_HANDLE, "c3", [] { return static_cast<VkPipeline>(VK_NULL_HANDLE); }, later, 1, [&] { asked = true; return fake; }) == VK_NULL_HANDLE);
        CHECK(later && !asked);
    }
    own::end_orders();
    CHECK_EQ(open.open, 0u);
}

// The driver makes one at once if only the vertex formats are new: no frame waits for it. This is what the card and driver of the test do, so it only
// counts where they can be asked.
NXTEST(a_new_format_at_once) {
    Rig r;
    REQUIRE(r.device() && own::start_orders(2));
    own::pipeline_result_for_test = nullptr;
    REQUIRE(r.own.init(*r.dev));
    REQUIRE(until(r, wall()) >= 0);
    auto other = wall();
    auto s = std::make_shared<own::Scene>(*other.world);
    s->draws.front().geometry.normal = {};   // so its format is that of nothing
    other.world = s;
    // Where the driver locks its cache nobody asks while one is being made (Intel's), so none may be.
    const auto t0 = std::chrono::steady_clock::now();
    while (own::order_counts().open && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(20)) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    CHECK_EQ(own::order_counts().open, 0u);
    const auto before = own::pipeline_counts();
    const int waited = until(r, other);
    const auto after = own::pipeline_counts();
    std::printf("    at once %u, refused %u, the longest question %.3f ms, %d frames waited\n", after.ready - before.ready, after.refused - before.refused, after.ready_ms, waited);
    CHECK(waited >= 0);
    // Others may have been too slow to say, and are not asked any more.
    if (r.dev->features().pipeline_cache_control && own::formats_come_free()) CHECK(after.ready + after.refused > before.ready + before.refused);
    if (after.refused == before.refused && after.ready > before.ready) CHECK_EQ(waited, 0);
}

// A driver that is slow to say whether a pipeline is ready is not asked again before the next start. One late answer is not enough, nor are a few among many,
// and what comes out of our cache does not count. The driver here is made up: a letter for each answer. f: at once that it is not ready; s: the same, late;
// m: made, late; k: out of our cache, late. NVIDIA's is known to answer at once and is always asked.
NXTEST(a_driver_that_is_slow_to_say) {
    static char next;
    static int asked;
    struct MadeUp {
        PFN_vkCreateGraphicsPipelines real = std::exchange(vkCreateGraphicsPipelines, answer);
        ~MadeUp() {
            vkCreateGraphicsPipelines = real;
            own::slow_driver_for_test = false;
            log_set_sink(nullptr, nullptr);
        }
        static VKAPI_ATTR VkResult VKAPI_CALL answer(VkDevice, VkPipelineCache, uint32_t, const VkGraphicsPipelineCreateInfo* info, const VkAllocationCallbacks*, VkPipeline* out) {
            ++asked;
            if (next != 'f') std::this_thread::sleep_for(std::chrono::milliseconds(8));
            if (next == 'f' || next == 's') return VK_PIPELINE_COMPILE_REQUIRED;
            for (auto* p = static_cast<const VkBaseInStructure*>(info->pNext); p; p = p->pNext)
                if (p->sType == VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO)
                    reinterpret_cast<const VkPipelineCreationFeedbackCreateInfo*>(p)->pPipelineCreationFeedback->flags =
                        VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT | (next == 'k' ? VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT : 0);
            *out = reinterpret_cast<VkPipeline>(uintptr_t{1});
            return VK_SUCCESS;
        }
    };
    Rig r;
    REQUIRE(r.device());
    if (!r.dev->features().pipeline_cache_control) {
        std::printf("    this driver cannot be asked\n");
        return;
    }
    own::pipeline_result_for_test = nullptr;
    const MadeUp driver;
    int said = 0;
    log_set_sink([](LogLevel, const char* line, void* user) { *static_cast<int*>(user) += std::strstr(line, "it is not asked any more") != nullptr; }, &said);
    const struct { const char* answers; int asked; } rounds[] = {{"sffff", 5}, {"ssff", 2}, {"sfsf", 3}, {"mmf", 2}, {"kkkkf", 5}, {"sfffffffsf", 10}, {"sfffffffssf", 10}};
    own::open_pipelines(*r.dev, "");
    if (own::formats_come_free()) {
        next = 's';
        asked = 0;
        for (int k = 0; k < 4; ++k) CHECK(!own::ready_pipeline(r.dev->device(), {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO}, "made up"));
        CHECK_EQ(asked, 4);
        CHECK_EQ(said, 0);
    }
    own::slow_driver_for_test = true;
    for (const auto& round : rounds) {
        bool busy = true;                        // the PC, so that an answer at once came late too
        for (int tries = 0; busy && tries < 20; ++tries) {
            own::open_pipelines(*r.dev, "");     // a new start asks again
            asked = said = 0;
            busy = false;
            for (const char* c = round.answers; *c; ++c) {
                next = *c;
                const int before = asked;
                const auto t0 = std::chrono::steady_clock::now();
                const VkPipeline p = own::ready_pipeline(r.dev->device(), {VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO}, "made up");
                if (*c == 'f') busy |= std::chrono::steady_clock::now() - t0 > std::chrono::milliseconds(3);
                CHECK_EQ(p != VK_NULL_HANDLE, asked != before && (*c == 'm' || *c == 'k'));
                if (p) vk_gauge_pipelines().sub(1);
            }
        }
        std::printf("    %s: asked %d times\n", round.answers, asked);
        CHECK(!busy);
        CHECK_EQ(asked, round.asked);
        CHECK_EQ(said, asked < static_cast<int>(std::strlen(round.answers)) ? 1 : 0);
    }
}

// The end comes while some are being made and others wait.
NXTEST(others_are_stopped) {
    for (const bool fetched : {false, true}) {
        Rig r;
        REQUIRE(r.device() && own::start_orders(1) && r.own.init(*r.dev));
        g_hold = !fetched;
        CHECK(!r.frame(shaded()));
        if (!fetched) continue;                  // all are left behind
        const auto t0 = std::chrono::steady_clock::now();
        while (own::order_counts().open && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(60)) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        CHECK_EQ(own::order_counts().open, 0u);  // made, and nobody has them
    }
}

// The process ends while one is being made: what is kept is not waited for. Later it is written after all.
NXTEST(leaving_does_not_wait) {
    std::error_code ec;
    std::filesystem::remove(place(), ec);
    Rig r;
    REQUIRE(r.device());
    own::open_pipelines(*r.dev, place().string());
    REQUIRE(own::start_orders(1) && r.own.init(*r.dev));
    REQUIRE(own::pipelines_fresh());
    g_hold = true;
    CHECK(!r.frame(wall()));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(!own::save_pipelines(true));
    CHECK(!std::filesystem::exists(place()));
    g_hold = false;
    CHECK(until(r, wall()) >= 0);
    const auto t0 = std::chrono::steady_clock::now();
    while (own::order_counts().open && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(60)) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    CHECK(own::save_pipelines(true));
    CHECK(std::filesystem::exists(place()));
    r.dev->wait_idle();
    std::filesystem::remove(place(), ec);
}

// A driver that cannot give its cache while it makes a pipeline: the threads begin no other one until the file is written, and a frame that waits comes first.
NXTEST(a_cache_that_is_locked) {
    static std::atomic<bool> held, blocked;
    static std::atomic<int> made, paused;
    struct Locked {
        Locked() {
            own::locked_cache_for_test = [](const char*) {
                while (held && !own::pipelines_stopped()) {
                    blocked = true;
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                blocked = false;
                paused += own::pipelines_pause();
                ++made;
            };
        }
        ~Locked() { own::locked_cache_for_test = nullptr; }
    };
    const auto within = [](auto done) {
        for (const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(20); !done(); std::this_thread::sleep_for(std::chrono::milliseconds(1)))
            if (std::chrono::steady_clock::now() > end) return false;
        return true;
    };
    std::error_code ec;
    for (const bool frame : {false, true}) {
        std::filesystem::remove(place(), ec);
        held = false;
        const Locked locked;
        Rig r;
        REQUIRE(r.device());
        own::open_pipelines(*r.dev, place().string());
        REQUIRE(own::start_orders(1) && r.own.init(*r.dev) && own::pipelines_fresh());
        held = true;
        r.own.ahead();
        const uint32_t all = own::order_counts().open;
        CHECK(all > 3);
        REQUIRE(within([] { return blocked.load(); }));
        const int before = made;
        paused = 0;
        std::atomic<int> saved{-1};
        std::thread writer([&] { saved = own::save_pipelines(); });
        CHECK(within([] { return own::pipelines_pause(); }));
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        CHECK(saved == -1 && own::order_counts().open == all && !std::filesystem::exists(place()));
        if (frame) CHECK(!r.frame(wall()) && own::orders_waiting());
        else held = false;
        CHECK(within([&] { return saved != -1; }));
        if (frame) CHECK_EQ(made.load(), before);
        else CHECK_EQ(paused.load(), 1);     // the one that was held, and none was begun after it
        CHECK_EQ(saved.load(), frame ? 0 : 1);
        CHECK_EQ(std::filesystem::exists(place()), !frame);
        CHECK(!own::pipelines_pause());
        writer.join();
        held = true;
        CHECK(within([] { return blocked.load() || !own::order_counts().open; }));
        if (blocked) {                       // no pause again so soon
            const auto t0 = std::chrono::steady_clock::now();
            CHECK(!own::save_pipelines() && !own::pipelines_pause());
            CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(2));
        }
        held = false;
        CHECK(within([&] { return made > before + 2; }));                // they go on
        if (frame) CHECK(until(r, wall()) >= 0);
    }
    std::filesystem::remove(place(), ec);
}

// What is asked for in advance keeps nobody waiting, and comes after what a frame needs.
NXTEST(asked_in_advance) {
    std::vector<int> turns;
    std::mutex m;
    std::atomic<bool> go{false};
    REQUIRE(own::start_orders(1));
    const auto ask = [&](int i, bool& later) {
        return own::order(VK_NULL_HANDLE, std::to_string(i), [&, i] {
            while (!go) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            const std::lock_guard lk(m);
            turns.push_back(i);
            return static_cast<VkPipeline>(VK_NULL_HANDLE);
        }, later);
    };
    const uint64_t asked = own::orders_asked();
    bool later = false;
    {
        const own::OrderAhead ahead;
        for (int i = 0; i < 4; ++i) {
            CHECK(ask(i, later) == VK_NULL_HANDLE);
            CHECK(later);
        }
    }
    CHECK(!own::orders_waiting());
    CHECK_EQ(own::orders_asked(), asked);
    (void)ask(3, later);
    CHECK(later && own::orders_waiting());
    CHECK_EQ(own::orders_asked(), asked + 1);
    go = true;
    const auto t0 = std::chrono::steady_clock::now();
    while (own::order_counts().open && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(20)) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    CHECK(!own::orders_waiting());
    (void)ask(3, later);
    CHECK(!later);                               // it failed, which is an answer
    own::end_orders();
    const auto at = [&](int i) { return std::find(turns.begin(), turns.end(), i) - turns.begin(); };
    REQUIRE(turns.size() == 4u);
    CHECK(at(3) <= 1);                           // the first may have been begun
}
