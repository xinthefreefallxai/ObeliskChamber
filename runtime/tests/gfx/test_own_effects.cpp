// SPDX-License-Identifier: GPL-3.0-or-later
// Our own renderer's last step (src/gfx/own/own_final.h), headless: a scene with known light goes in, and the picture is read back. Covers the
// tone curve in each of the three encodings against the same formulas on the CPU, the measured exposure, the bloom, the split view, changes
// of size and encoding while frames are in flight, and a scene without settings. Then the sky, the fog and the particles in the whole renderer. Validation must report nothing for the whole group.
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include "nvn_present_pass.h"
#include "nxrt/gauge.h"
#include "nxrt/gfx.h"
#include "nxrt/log.h"
#include "nxrt/own_reading.h"
#include "nxrt/own_scene.h"
#include "own/own_final.h"
#include "own/own_blurs.h"
#include "own/own_focus.h"
#include "own/own_orders.h"
#include "own/own_particle_way.h"
#include "own/own_renderer.h"
#include "own/own_sky.h"
#include "own/own_vk.h"
#include "one_pipeline_store.h"
#include "sdr_output.h"
#include "test_framework.h"
#include "own/shaders/spv/fog_test.comp.inc"
NXTEST_GROUP(gfx_own_effects)

using namespace nxrt;
using namespace nxrt::gfx;

namespace {
constexpr uint32_t kW = 128, kH = 96;
struct Rgb { float r, g, b, a = 1; };
using Paint = std::function<Rgb(uint32_t x, uint32_t y)>;
using Encoding = own::Output::Encoding;

uint16_t half(float f) {                  // too small ones become 0
    if (std::isnan(f)) return 0x7e00;
    if (f < 0) return static_cast<uint16_t>(half(-f) | 0x8000);
    if (!(f >= 6.2e-5f)) return 0;
    if (f > 65504.0f) return std::isinf(f) ? 0x7c00 : 0x7bff;
    int e = 0;
    const float m = std::frexp(f, &e);    // 0.5 to 1
    return static_cast<uint16_t>(((e + 14) << 10) + std::lround((m * 2 - 1) * 1024));
}

// True: since `asked` a frame wanted a pipeline that was not made yet. It is made now, and the frame has to be drawn again.
bool made_since(uint64_t asked) {
    if (own::orders_asked() == asked) return false;
    for (int i = 0; i < 60000 && own::orders_waiting(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    CHECK(!own::orders_waiting());
    return !own::orders_waiting();
}

struct Rig {
    gfxtest::SdrOutput sdr;
    std::unique_ptr<Device> dev;
    std::unique_ptr<Renderer> rend;
    nvn::be::PresentPass pass;
    own::Retired retired;
    own::Targets targets;
    own::Shared shared;
    own::Final fin;
    std::vector<Image> images;
    Image game;                           // a plain green picture
    uint64_t frame = 0;
    Buffer measured;                      // what the last frame measured, once somebody asked for it
    float people = 0;                     // what the last frame of show gave for people, with ask_people
    float exposure = 0;                   // the same for the place
    bool ask_people = false;

    explicit Rig(own::Final::Clock clock = std::chrono::steady_clock::now) : fin(clock) {}
    uint32_t wide = kW, high = kH;        // of what is shown
    bool make(uint32_t shown_w = kW, uint32_t shown_h = kH) {
        wide = shown_w;
        high = shown_h;
        DeviceDesc dd;
        dd.validation = 1;
        dd.headless = 1;
        std::string err;
        dev = Device::create(dd, &err);
        if (!dev) { std::printf("    device: %s\n", err.c_str()); return false; }
        CHECK(dev->validation_enabled());
        RendererDesc rd;
        rd.headless_width = shown_w;
        rd.headless_height = shown_h;
        rend = Renderer::create(*dev, rd, &err);
        if (!rend || !pass.init(*dev, rend->format())) return false;
        shared.dev = dev.get();
        shared.retired = &retired;
        shared.targets = &targets;
        game = paint([](uint32_t, uint32_t) { return Rgb{0, 1, 0}; });
        return game && fin.init(shared);
    }
    ~Rig() {
        if (!dev) return;
        dev->wait_idle();
        pass.shutdown();
        fin.shutdown(shared);
        targets.shutdown(*dev);
        retired.all(*dev);
        for (Image& i : images) dev->destroy_image(i);
        if (measured) dev->destroy_buffer(measured);
        rend.reset();
        const ValidationStats v = dev->validation_stats();
        if (!v.first_error.empty()) std::printf("      first error: %s\n", v.first_error.c_str());
        CHECK_EQ(v.errors, 0ull);
        CHECK_EQ(v.warnings, 0ull);
        CHECK_EQ(dev->memory_stats().allocations, 0ull);
    }
    // over: an image of this size that gets the new content in place.
    Image paint(const Paint& at, uint32_t w = kW, uint32_t h = kH, VkImageUsageFlags more = 0, const Image* over = nullptr) {
        Buffer b;
        Image i = over ? *over : Image{};
        ImageDesc id;
        id.width = w;
        id.height = h;
        id.format = VK_FORMAT_R16G16B16A16_SFLOAT;
        id.usage |= more;
        id.name = "own test scene";
        if (dev->create_buffer(VkDeviceSize{w} * h * 8, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, MemoryUse::Upload, &b, "own test pixels") != VK_SUCCESS) return {};
        if (over || dev->create_image(id, &i) == VK_SUCCESS) {
            auto* px = static_cast<uint16_t*>(b.mapped);
            for (uint32_t y = 0; y < h; ++y)
                for (uint32_t x = 0; x < w; ++x) {
                    const Rgb c = at(x, y);
                    for (const float f : {c.r, c.g, c.b, c.a}) *px++ = half(f);
                }
            dev->flush_buffer(b);
            dev->submit_once([&](VkCommandBuffer cb) {
                own::image_barrier(cb, i.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                   VK_PIPELINE_STAGE_2_TRANSFER_BIT, 0, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
                VkBufferImageCopy r = {};
                r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                r.imageExtent = {w, h, 1};
                vkCmdCopyBufferToImage(cb, b.buffer, i.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
                own::image_barrier(cb, i.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                   VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                                   VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            });
            if (!over) images.push_back(i);
        }
        dev->destroy_buffer(b);
        return i;
    }
    bool copy_exposure(const own::Context& c) {
        if (!measured && (dev->create_buffer(16, VK_BUFFER_USAGE_TRANSFER_DST_BIT, MemoryUse::Readback, &measured, "own test exposure") != VK_SUCCESS || !measured.mapped))
            return false;
        VkMemoryBarrier2 b = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        b.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        b.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
        b.dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
        b.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
        VkDependencyInfo d = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        d.memoryBarrierCount = 1;
        d.pMemoryBarriers = &b;
        vkCmdPipelineBarrier2(c.cb, &d);
        const VkBufferCopy all = {0, 0, 16};
        vkCmdCopyBuffer(c.cb, c.exposure_buffer, measured.buffer, 1, &all);
        b.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
        b.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        b.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
        b.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
        vkCmdPipelineBarrier2(c.cb, &d);
        return true;
    }
    own::ResolveTexture texture = nullptr;
    std::shared_ptr<const own::Light> light;
    bool enlarged = false;                // an upscaler made the scenes
    bool no_early = false;                // the early step had no memory for its picture
    VkImageView surface = VK_NULL_HANDLE; // where people are
    VkImageView depth = VK_NULL_HANDLE;   // the scene's, for fog. With uniforms
    own::FrameUniforms uniforms = {};
    // Shows the scene for some frames and reads the last one.
    std::vector<uint8_t> show(const Image& scene, const own::Effects* e, const own::Output& out = {}, bool split = false, int frames = 1, bool read = true) {
        std::vector<uint8_t> px;
        uint32_t w = 0, h = 0;
        own::FrameScene s;
        s.light = light;
        s.effects = std::shared_ptr<const own::Effects>(std::shared_ptr<void>(), e);   // not owned
        for (int i = 0; i < frames; ++i) {
            FrameInfo fi;
            if (!rend->begin_frame(&fi)) return {};
            const uint64_t asked = own::orders_asked();
            if (read && i == frames - 1) rend->capture_next_frame(&px, &w, &h);
            retired.collect(*dev, ++frame, own::kSlots);
            own::Context c;
            c.cb = fi.cmd;
            c.slot = fi.slot % own::kSlots;
            c.number = frame;
            c.scene = &s;
            c.texture = texture;
            c.extent = {scene.extent.width, scene.extent.height};
            c.area.extent = {split ? c.extent.width / 2 : c.extent.width, c.extent.height};
            const float across = static_cast<float>(c.extent.width), high = static_cast<float>(c.extent.height);
            c.viewport = {0, high, across, -high, 0, 1};      // the first row is the top
            c.surface_image = surface;
            c.uniforms = &uniforms;
            const Image* seen = &scene;                       // as own::Renderer does it: the early step before all that comes later
            if (own::Final::wants_contrast(s) || own::Final::wants_soft_glow(s)) {
                fin.prepare(c, shared);
                fin.measure(c, shared, scene.view);
                if (no_early) fin.neighbourhood(c, shared, scene.view, depth);
                else seen = fin.fogged(c, shared, scene, depth);
                CHECK(seen != nullptr);
                if (!seen) return {};
                fin.soft_glow(c, shared, *seen);
            }
            const VkImageView v = fin.record(c, shared, seen->view, split ? game.view : VK_NULL_HANDLE, out, seen == &scene ? depth : VK_NULL_HANDLE, enlarged);
            const bool copied = ask_people && c.exposure_buffer && copy_exposure(c);
            pass.record(fi.cmd, fi.view, fi.extent, v ? v : game.view, v ? c.extent : VkExtent2D{kW, kH}, nullptr, false);
            rend->end_frame();
            if (copied) dev->wait_idle();
            people = copied ? static_cast<const float*>(measured.mapped)[3] : c.people;
            exposure = copied ? static_cast<const float*>(measured.mapped)[0] : c.exposure;
            if (made_since(asked)) { --i; continue; }
            CHECK(v != VK_NULL_HANDLE);
            if (!v) return {};
        }
        CHECK(!read || (w == wide && h == high));
        return px;
    }
};

const uint8_t* at(const std::vector<uint8_t>& px, uint32_t x, uint32_t y) { return &px[(size_t{y} * kW + x) * 4]; }
// The largest step between two pictures, of 255. Without one of them: 256.
int apart(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
    if (a.empty() || a.size() != b.size()) return 256;
    int most = 0;
    for (size_t i = 0; i < a.size(); ++i) most = std::max(most, std::abs(int{a[i]} - int{b[i]}));
    return most;
}
// Shows a scene whose early step had no memory for its picture: the last step does its work.
std::vector<uint8_t> show_late(Rig& r, const Image& scene, const own::Effects& e) {
    r.no_early = true;
    std::vector<uint8_t> px = r.show(scene, &e);
    r.no_early = false;
    return px;
}
bool near(int a, float b, int by = 1) { return std::abs(static_cast<float>(a) - b) <= static_cast<float>(by) + 0.01f; }

// The formulas of shaders/final.frag once more, for grey.
float curve(float x, const own::ToneCurve& t, float top) {
    const float a = t.contrast, m = t.start, len = (top - m) * t.length / a, left = top - (m + a * len);
    const float s = std::clamp(x / m, 0.0f, 1.0f), w = s * s * (3 - 2 * s);
    if (x >= m + len) return top - left * std::exp(-a / left * (x - m - len));
    return m * std::pow(std::max(x, 1e-9f) / m, t.toe) * (1 - w) + (m + a * (x - m)) * w;
}
float srgb(float c) { return 255 * (c <= 0.0031308f ? 12.92f * c : 1.055f * std::pow(std::min(c, 1.0f), 1 / 2.4f) - 0.055f); }
float pq(float nits) {
    const float y = std::pow(nits / 10000, 0.1593017578125f);
    return 255 * std::pow((0.8359375f + 18.8515625f * y) / (1 + 18.6875f * y), 78.84375f);
}
own::Effects plain_exposure() {           // the scene's light as it is, no bloom
    own::Effects e;
    e.exposure.automatic = false;
    e.bloom.strength = 0;
    return e;
}
float linear(uint8_t v) { const float c = v / 255.0f; return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f); }
Paint flat(float v) { return [v](uint32_t, uint32_t) { return Rgb{v, v, v}; }; }
// Stored colours as the scene has them, which is what the reader of the game's settings and the shaders of surfaces give: turned once.
std::array<float, 3> in_scene(const std::array<float, 3>& c, const own::ToneCurve& tone = {}) { return own::turned(own::to_working(tone), c); }
own::Ramp in_scene(own::Ramp ramp) {
    for (auto& c : ramp) c = in_scene(c);
    return ramp;
}
Paint in_scene(Paint stored, const own::ToneCurve& tone = {}) {
    return [stored = std::move(stored), tone](uint32_t x, uint32_t y) {
        const Rgb c = stored(x, y);
        const auto t = in_scene({c.r, c.g, c.b}, tone);
        return Rgb{t[0], t[1], t[2]};
    };
}
}  // namespace

NXTEST(curve_and_encodings) {
    Rig r;
    REQUIRE(r.make());
    const float steps[8] = {0.0f, 0.02f, 0.1f, 0.18f, 0.5f, 1.0f, 3.0f, 40.0f};
    const Image scene = r.paint([&](uint32_t x, uint32_t) { const float v = steps[x / 16]; return Rgb{v, v, v}; });
    REQUIRE(scene);
    own::Effects e = plain_exposure();
    const own::ToneCurve& t = e.tone;
    own::Output linear, hdr10;
    linear.encoding = Encoding::Linear;
    linear.peak = 4.0f;
    linear.gain = 0.25f;                  // so that what is above white can be seen in the 8 bits of the test's picture
    hdr10.encoding = Encoding::Pq;
    const std::vector<uint8_t> a = r.show(scene, &e), b = r.show(scene, &e, linear), c = r.show(scene, &e, hdr10);
    REQUIRE(!a.empty() && !b.empty() && !c.empty());
    for (int i = 0; i < 8; ++i) {
        const uint32_t x = i * 16 + 8;
        const float sdr = srgb(curve(steps[i], t, t.white) / t.white), lin = 255 * 0.25f * curve(steps[i], t, 4.0f) / t.white,
                    ten = pq(t.nits * curve(steps[i], t, t.peak));
        for (int k = 0; k < 3; ++k) {
            CHECK(near(at(a, x, 40)[k], sdr));
            CHECK(near(at(b, x, 40)[k], lin));
            CHECK(near(at(c, x, 40)[k], ten));
        }
    }
    CHECK_EQ(at(a, 8, 40)[0], 0);
    CHECK_EQ(at(a, 120, 40)[0], 255);
    // Without a peak the curve of a linear picture ends at the ordinary white, also at one below 1, and so does our half of the split view.
    linear.peak = 0;
    for (const float white : {t.white, 0.94f}) {
        e.tone.white = white;
        const std::vector<uint8_t> whole = r.show(scene, &e, linear), split = r.show(scene, &e, linear, true);
        REQUIRE(!whole.empty() && !split.empty());
        for (int i = 0; i < 8; ++i) CHECK(near(at(whole, i * 16 + 8, 40)[1], 255 * 0.25f * curve(steps[i], t, white) / white));
        CHECK(std::equal(at(split, 0, 40), at(split, 60, 40), at(whole, 0, 40)) && at(split, 100, 40)[1] == 255);
    }
    // Without settings: the plain picture, and the same brightness in the other encodings.
    const std::vector<uint8_t> p = r.show(scene, nullptr), pl = r.show(scene, nullptr, linear), pp = r.show(scene, nullptr, hdr10);
    CHECK(near(at(p, 72, 9)[1], 255 * std::pow(0.5f, 1 / 2.2f)));
    CHECK(near(at(pl, 104, 9)[1], 255 * 0.75f));
    CHECK(near(at(pp, 72, 9)[1], pq(hdr10.paper_nits * 0.5f)));
}

NXTEST(stored_colours) {                   // what the game's pictures lose of a colour on the way
    Rig r;
    REQUIRE(r.make());
    const float steps[8] = {0.02f, 0.05f, 0.1f, 0.18f, 0.3f, 0.5f, 1.0f, 40.0f};   // at the last one the curve is flat: only what is lost after it counts
    const Image scene = r.paint([&](uint32_t x, uint32_t) { const float v = steps[x / 16]; return Rgb{v, v, v}; });
    REQUIRE(scene);
    // The mean of what is left when values from 1 to 2 are cut off after 6 and 5 bits, counted.
    float left[2] = {};
    constexpr int kValues = 100000;
    for (int i = 0; i < kValues; ++i) {
        const float v = std::exp2((static_cast<float>(i) + 0.5f) / kValues);
        for (int k = 0; k < 2; ++k) left[k] += std::floor(v * (k ? 32.0f : 64.0f)) / (k ? 32.0f : 64.0f) / v / kValues;
    }
    own::Effects e = plain_exposure();
    e.tone.wide = false;
    for (const auto& [before, after] : {std::pair{2, 1}, std::pair{2, 0}, std::pair{0, 1}}) {
        e.tone.cut_before = before;
        e.tone.cut_after = after;
        const std::vector<uint8_t> a = r.show(scene, &e);
        REQUIRE(!a.empty());
        for (int i = 0; i < 8; ++i)
            for (int k = 0; k < 3; ++k) {
                const float one = left[k == 2], was = srgb(curve(steps[i], e.tone, e.tone.white) / e.tone.white);
                const float want = srgb(static_cast<float>(std::pow(one, after)) * curve(steps[i] * static_cast<float>(std::pow(one, before)), e.tone, e.tone.white) / e.tone.white);
                CHECK(near(at(a, i * 16 + 8, 40)[k], want));
                if (i < 7 && before) CHECK(at(a, i * 16 + 8, 40)[k] < was);
                if (i == 7) CHECK(after ? at(a, i * 16 + 8, 40)[k] < 255 : at(a, i * 16 + 8, 40)[k] == 255);
            }
    }
}

NXTEST(colours) {
    Rig r;
    REQUIRE(r.make());
    const Paint stored = [](uint32_t x, uint32_t) { return x < kW / 2 ? Rgb{6, 0, 0} : Rgb{0.05f, 0.1f, 0.02f}; };
    own::Effects e = plain_exposure();
    e.tone.wide = false;
    const std::vector<uint8_t> narrow = r.show(r.paint(stored), &e);
    e.tone.wide = true;
    const Image scene = r.paint(in_scene(stored, e.tone));
    const std::vector<uint8_t> wide = r.show(scene, &e);
    REQUIRE(!narrow.empty() && !wide.empty());
    CHECK(at(narrow, 20, 20)[0] > 250 && at(narrow, 20, 20)[1] == 0 && at(narrow, 20, 20)[2] == 0);
    CHECK(at(wide, 20, 20)[0] > 250 && at(wide, 20, 20)[1] > 60);             // a very bright red turns towards white
    const float want[3] = {0.05f, 0.1f, 0.02f};
    for (int k = 0; k < 3; ++k) CHECK(near(at(narrow, 100, 20)[k], srgb(curve(want[k], e.tone, e.tone.white) / e.tone.white)));
    // One matrix undoes the other: a curve that changes nothing gives the colour back.
    e.tone.toe = 1.0f;
    const std::vector<uint8_t> same = r.show(scene, &e);
    for (int k = 0; k < 3; ++k) CHECK(near(at(same, 100, 20)[k], srgb(want[k] / e.tone.white)));
    // The same numbers meant as Display P3 are a purer colour.
    e.tone.p3 = true;
    const std::vector<uint8_t> p3 = r.show(r.paint(in_scene(stored, e.tone)), &e);
    const float pure[3] = {1.2249f * want[0] - 0.2247f * want[1], 1.0420f * want[1] - 0.0420f * want[0], 1.0979f * want[2] - 0.0197f * want[0] - 0.0786f * want[1]};
    for (int k = 0; k < 3; ++k) CHECK(near(at(p3, 100, 20)[k], srgb(pure[k] / e.tone.white)));
    // The game's HDR picture is in BT.2020: a green that BT.709 has not stays as pure as it was. In BT.709 it would come back with 0.069 red.
    const Image leaf = r.paint(in_scene([](uint32_t, uint32_t) { return Rgb{0, 0.2f, 0}; }, e.tone));
    own::Output hdr;
    hdr.encoding = Encoding::Linear;
    hdr.peak = 4.0f;
    hdr.gain = 4.0f * e.tone.white;
    hdr.wide = true;
    const std::vector<uint8_t> kept = r.show(leaf, &e, hdr);
    REQUIRE(!kept.empty());
    const float green[3] = {0.1986f * 0.2f, 0.9418f * 0.2f, 0.0176f * 0.2f};
    for (int k = 0; k < 3; ++k) CHECK(near(at(kept, 100, 20)[k], 255 * 4 * green[k]));
    // Without the game's settings the scene is in BT.709 and has to get there too.
    hdr.gain = 1.0f;
    const Image red = r.paint([](uint32_t, uint32_t) { return Rgb{1, 0, 0}; });
    const std::vector<uint8_t> plain = r.show(red, nullptr, hdr);
    REQUIRE(!plain.empty());
    const float turned[3] = {0.6274f, 0.0691f, 0.0164f};
    for (int k = 0; k < 3; ++k) CHECK(near(at(plain, 100, 20)[k], 255 * turned[k]));
    // The gain counts without the curve too, with settings and without, in both primaries.
    own::Effects bare = plain_exposure();
    bare.tone.contrast = 0;
    const Image grey = r.paint([](uint32_t, uint32_t) { return Rgb{0.8f, 0.8f, 0.8f}; });
    for (const bool wide : {false, true}) {
        hdr.wide = wide;
        for (const own::Effects* s : {static_cast<const own::Effects*>(nullptr), static_cast<const own::Effects*>(&bare)}) {
            for (const float gain : {0.25f, 0.5f}) {
                hdr.gain = gain;
                const std::vector<uint8_t> px = r.show(grey, s, hdr);
                REQUIRE(!px.empty());
                for (int k = 0; k < 3; ++k) CHECK(near(at(px, 100, 20)[k], 255 * 0.8f * gain));
            }
        }
    }
}

NXTEST(working_primaries) {                // own_color.h: white stays white
    own::ToneCurve tone;
    CHECK(own::to_working(tone) == own::kBt709ToBt2020);
    tone.p3 = true;
    CHECK(own::to_working(tone) == own::kP3ToBt2020);
    tone.wide = false;
    CHECK(own::to_working(tone) == own::kNoChange);
    for (const auto& m : {own::kBt709ToBt2020, own::kP3ToBt2020})
        for (const float v : own::turned(m, {1, 1, 1})) CHECK(std::abs(v - 1) < 1e-4f);
    const auto red = own::turned(own::kBt709ToBt2020, {1, 0, 0});
    CHECK(red[0] > 0.62f && red[0] < 0.63f && red[1] > 0.06f && red[2] > 0.01f);   // rows, not columns
    const own::FrameUniforms u{};
    for (int i = 0; i < 12; ++i) CHECK(u.working[i] == (i % 5 == 0 && i < 11 ? 1.0f : 0.0f));
    static_assert(offsetof(own::FrameUniforms, working) == 176 && sizeof(own::FrameUniforms) == 224);   // std140, as shaders/frame.glsl
}

NXTEST(grading) {
    Rig r;
    REQUIRE(r.make());
    const Paint stored = [](uint32_t x, uint32_t) { return x < 42 ? Rgb{0.05f, 0.05f, 0.05f} : x < 84 ? Rgb{0.4f, 0.4f, 0.4f} : Rgb{0.9f, 0.3f, 0.2f}; };
    const Image scene = r.paint(in_scene(stored)), narrow = r.paint(stored);
    own::Effects e = plain_exposure();
    const std::vector<uint8_t> before = r.show(scene, &e);
    e.grade.on = true;
    const std::vector<uint8_t> neutral = r.show(scene, &e);
    REQUIRE(!before.empty() && !neutral.empty());
    for (const uint32_t x : {20u, 60u, 110u})
        for (int k = 0; k < 3; ++k) CHECK(near(at(neutral, x, 50)[k], at(before, x, 50)[k]));

    own::Effects grey = e, turned = e, cool = e, warm = e, green = e, dark = e, half_light = e;
    grey.grade.saturation = 0;
    const std::vector<uint8_t> a = r.show(scene, &grey);
    CHECK(near(at(a, 110, 50)[0], at(a, 110, 50)[1]) && near(at(a, 110, 50)[1], at(a, 110, 50)[2]));
    // The hue turns on the colour circle, from green towards red: red becomes blue, and the strongest and the weakest channel keep their values.
    own::Effects plain = e;
    plain.tone.wide = turned.tone.wide = false;            // shown in the space it is graded in, so that whole channels can be compared
    turned.grade.hue = 120;
    const std::vector<uint8_t> b = r.show(narrow, &turned), p = r.show(narrow, &plain);
    CHECK(near(at(b, 110, 50)[2], at(p, 110, 50)[0], 2) && near(at(b, 110, 50)[0], at(p, 110, 50)[1], 2) && near(at(b, 110, 50)[1], at(p, 110, 50)[2], 2));
    CHECK(near(at(b, 60, 50)[0], at(p, 60, 50)[0]));
    turned.grade.hue = -60;                                // the orange red becomes a greenish yellow
    const std::vector<uint8_t> y = r.show(narrow, &turned);
    CHECK(near(at(y, 110, 50)[1], at(p, 110, 50)[0], 2) && near(at(y, 110, 50)[2], at(p, 110, 50)[2], 2));
    CHECK(at(y, 110, 50)[0] < at(y, 110, 50)[1] && at(y, 110, 50)[0] > at(y, 110, 50)[2] + 60);
    turned.tone.wide = true;
    const std::vector<uint8_t> z = r.show(scene, &turned);
    CHECK(near(at(z, 60, 50)[0], at(before, 60, 50)[0]) && at(z, 110, 50)[1] > at(before, 110, 50)[1] + 40);
    cool.grade.temperature = 4500;
    warm.grade.temperature = 9000;
    green.grade.tint = 0.5f;
    const std::vector<uint8_t> c = r.show(scene, &cool), d = r.show(scene, &warm), g = r.show(scene, &green);
    CHECK(at(c, 60, 50)[2] > at(c, 60, 50)[0] + 10);
    CHECK(at(d, 60, 50)[0] > at(d, 60, 50)[2] + 10);
    CHECK(at(g, 60, 50)[1] + 5 < at(g, 60, 50)[0] && at(g, 60, 50)[1] + 5 < at(g, 60, 50)[2]);   // corrects for green light
    own::Effects ember = e;                                // so warm and so far off the line that such a light has less than no blue: then none is left, not very much
    ember.grade.temperature = 2480;
    ember.grade.tint = 0.68f;
    const std::vector<uint8_t> w = r.show(scene, &ember);
    CHECK(at(w, 60, 50)[2] < 5 && at(w, 60, 50)[0] > 60 && at(w, 60, 50)[1] > 60 && at(w, 60, 50)[0] < 240 && at(w, 60, 50)[1] < 240);
    dark.grade.shadows[0] = 2;            // the darkest part only
    const std::vector<uint8_t> f = r.show(scene, &dark);
    CHECK(at(f, 20, 50)[0] > at(before, 20, 50)[0] + 10 && at(f, 20, 50)[1] == at(neutral, 20, 50)[1]);
    CHECK(near(at(f, 60, 50)[0], at(before, 60, 50)[0]));
    // The filter comes after the split by brightness: a dark one does not make a bright part count as dark.
    dark.grade.gain[0] = dark.grade.gain[1] = dark.grade.gain[2] = 0.3f;
    dark.grade.shadows[1] = dark.grade.shadows[2] = 2;
    CHECK(near(at(r.show(scene, &dark), 60, 50)[0], srgb(curve(0.12f, e.tone, e.tone.white) / e.tone.white), 2));
    for (float& v : half_light.grade.gain) v = 0.5f;
    CHECK(near(at(r.show(scene, &half_light), 60, 50)[0], srgb(curve(0.2f, e.tone, e.tone.white) / e.tone.white)));
}

// Where the neighbourhood is brighter than the exposure's middle, that distance shrinks: not the drawing in it, and nothing beside it.
NXTEST(local_contrast) {
    Rig r;
    REQUIRE(r.make());
    auto noon = std::make_shared<own::Light>();
    *noon = {{0.6f, 0.8f, 0}, {2000, 2000, 2000}, {400, 400, 400}, {9, 9, 9}};
    r.light = noon;
    own::Effects e;
    e.bloom.strength = 0;
    e.exposure.slope = 0;
    e.exposure.bias = std::log2(100 / 3.14159265f) + 3;    // 100 becomes 0.18
    const Image window = r.paint([](uint32_t x, uint32_t y) { const float v = x < 64 ? 50.0f : x == 100 ? 2200.0f : y > 90 ? 0.0f : 1600.0f; return Rgb{v, v, v}; });
    const auto shown = [&](float light) { return srgb(curve(light, e.tone, e.tone.white) / e.tone.white); };
    const std::vector<uint8_t> before = r.show(window, &e);
    e.exposure.bright_contrast = 0.5f;
    const std::vector<uint8_t> after = r.show(window, &e);
    REQUIRE(!before.empty() && !after.empty());
    CHECK(near(at(before, 80, 50)[0], shown(0.18f * 16)) && near(at(after, 80, 50)[0], shown(0.18f * 4), 3));   // four stops above it become two
    CHECK(near(at(after, 100, 50)[0], shown(0.18f * 22 / 4), 8) && at(after, 100, 50)[0] > at(after, 80, 50)[0] + 5);
    CHECK(near(at(after, 65, 50)[0], at(after, 80, 50)[0], 3));
    for (const uint32_t x : {4u, 40u, 60u, 63u}) CHECK_EQ(at(after, x, 50)[0], at(before, x, 50)[0]);
    CHECK_EQ(at(after, 80, 94)[0], at(before, 80, 94)[0]);
    CHECK(apart(show_late(r, window, e), after) <= 1);
    e.exposure.offset = 1;                                 // a shift of the exposure leaves the middle where it is
    CHECK(near(at(r.show(window, &e), 80, 50)[0], shown(0.18f * 2), 3));
    e.exposure.offset = 0;
    e.bloom.strength = 1;                                  // the glow goes by the result
    e.bloom.threshold = 1.5f;
    const std::vector<uint8_t> dim = r.show(window, &e);
    e.exposure.bright_contrast = 1;
    const std::vector<uint8_t> glow = r.show(window, &e);
    REQUIRE(!dim.empty() && !glow.empty());
    CHECK(near(at(dim, 60, 50)[0], at(before, 60, 50)[0]) && at(glow, 60, 50)[0] > at(before, 60, 50)[0] + 10);
    e.exposure.bright_contrast = 0.5f;
    e.soft_glow.amount = 0.5f;
    CHECK(!r.show(window, &e, {}, true).empty());          // with everything that reads it, in the split view, and by the measured brightness
    e.exposure.slope = 1;
    CHECK(!r.show(window, &e, {}, true, 3).empty());
    r.light = nullptr;
    CHECK(!r.show(window, &e).empty());
}

// Where a dark and a bright side stand near each other, the brightnesses between them, which a smoothed edge has, come out between too and in
// their order: else a light and a dark line stand beside it. Bands of both, wide enough that the grid's samples seldom fall between them, with
// a few such points at every second border.
NXTEST(local_contrast_between_two_sides) {
    Rig r;
    REQUIRE(r.make());
    auto noon = std::make_shared<own::Light>();
    *noon = {{0.6f, 0.8f, 0}, {2000, 2000, 2000}, {400, 400, 400}, {9, 9, 9}};
    r.light = noon;
    own::Effects e;
    e.bloom.strength = 0;
    e.exposure.slope = 0;
    e.exposure.bias = std::log2(100 / 3.14159265f) + 3;    // 100 becomes 0.18
    e.exposure.bright_contrast = 0.5f;
    const auto step = [](uint32_t x, uint32_t y) {          // 0: dark, 9: bright, two stops apart
        if (y % 12 == 5 && x % 4 == 0) return 1 + x / 4 % 8;
        return y % 12 < 6 ? 0u : 9u;
    };
    for (const float dark : {60.0f, 80.0f, 90.0f, 100.0f, 120.0f, 140.0f}) {   // wherever the two lie to the heights of the grid
        const std::vector<uint8_t> out = r.show(r.paint([&](uint32_t x, uint32_t y) { const float v = dark * std::exp2(2 * static_cast<float>(step(x, y)) / 9); return Rgb{v, v, v}; }), &e);
        REQUIRE(!out.empty());
        float sum[10] = {}, count[10] = {};
        for (uint32_t y = 16; y < 80; ++y)
            for (uint32_t x = 24; x < 104; ++x) sum[step(x, y)] += static_cast<float>(at(out, x, y)[0]), count[step(x, y)] += 1;
        for (int i = 1; i < 10; ++i) CHECK(sum[i] / count[i] > sum[i - 1] / count[i - 1]);
    }
    for (const float apart : {3.0f, 3.5f, 4.0f, 5.0f}) {    // a dark frame and bright glass: what lies between may become alike, but never darker than what was darker
        for (const float dark : {60.0f, 80.0f, 100.0f, 140.0f}) {
            const std::vector<uint8_t> out = r.show(r.paint([&](uint32_t x, uint32_t y) { const float v = dark * std::exp2(apart * static_cast<float>(step(x, y)) / 9); return Rgb{v, v, v}; }), &e);
            REQUIRE(!out.empty());
            float sum[10] = {}, count[10] = {};
            for (uint32_t y = 16; y < 80; ++y)
                for (uint32_t x = 24; x < 104; ++x) sum[step(x, y)] += static_cast<float>(at(out, x, y)[0]), count[step(x, y)] += 1;
            for (int i = 1; i < 10; ++i) CHECK(sum[i] / count[i] > sum[i - 1] / count[i - 1] - 1);
            CHECK(sum[9] / count[9] > sum[0] / count[0] + 20);
        }
    }
}

// A bright window beside a wall that goes from lit to dark within a cell of the grid or two: the smoothed edge between them stays between the two there as well.
NXTEST(local_contrast_beside_a_fading_wall) {
    Rig r;
    REQUIRE(r.make());
    auto noon = std::make_shared<own::Light>();
    *noon = {{0.6f, 0.8f, 0}, {2000, 2000, 2000}, {400, 400, 400}, {9, 9, 9}};
    r.light = noon;
    own::Effects e;
    e.bloom.strength = 0;
    e.exposure.slope = 0;
    e.exposure.bias = std::log2(100 / 3.14159265f) + 3;    // 100 becomes 0.18
    constexpr uint32_t edge = 64;                          // a column of the window's light in shares: the smoothed edge
    for (const float scale : {0.5f, 0.3f})
        for (const float rows : {4.0f, 8.0f})              // a cell is a little more than 4 high
            for (const float lit : {200.0f, 400.0f}) {
                e.exposure.bright_contrast = scale;
                const auto wall = [&](uint32_t y) { return lit * std::exp2(-4 * std::clamp((static_cast<float>(y) - 46) / rows, 0.0f, 1.0f)); };
                const auto show = [&](float share) {
                    return r.show(r.paint([&](uint32_t x, uint32_t y) { const float s = x < edge ? 0 : x == edge ? share : 1, v = wall(y) + (3200 - wall(y)) * s; return Rgb{v, v, v}; }), &e);
                };
                for (const float share : {0.1f, 0.3f, 0.6f}) {
                    const std::vector<uint8_t> out = show(share);
                    REQUIRE(!out.empty());
                    for (uint32_t y = 40; y < 62; ++y) {
                        const int dark = at(out, edge - 1, y)[0], is = at(out, edge, y)[0], glass = at(out, edge + 1, y)[0];
                        char where[120];
                        std::snprintf(where, sizeof where, "scale %g, %g rows, lit %g, share %g, row %u: %d between %d and %d", scale, rows, lit, share, y, is, dark, glass);
                        CHECK_MSG(is >= std::min(dark, glass) - 8 && is <= std::max(dark, glass) + 8, where);
                    }
                }
            }
}

// It goes by the picture with the fog by distance, and the fog by height lies over it and keeps its whole share.
NXTEST(local_contrast_between_the_fogs) {
    Rig r;
    REQUIRE(r.make());
    auto noon = std::make_shared<own::Light>();
    *noon = {{0.6f, 0.8f, 0}, {2000, 2000, 2000}, {400, 400, 400}, {9, 9, 9}};
    r.light = noon;
    const float m[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0.1f, 0, 0, -1, 0};
    std::copy(std::begin(m), std::end(m), r.uniforms.clip);
    const Image depth = r.paint(flat(0.002f));             // 50 m away
    REQUIRE(depth);
    r.depth = depth.view;
    own::Effects e;
    e.bloom.strength = 0;
    e.exposure.slope = 0;
    e.exposure.bias = std::log2(100 / 3.14159265f) + 3;    // 100 becomes 0.18
    e.exposure.bright_contrast = 0.5f;
    const auto shown = [&](float light) { return srgb(curve(light, e.tone, e.tone.white) / e.tone.white); };
    const Image bright = r.paint(flat(1600)), dark = r.paint(flat(50));
    REQUIRE(bright && dark);
    // Black fog takes half of what is left of the wall: 1600 is four stops above the middle, two after the contrast, and one after the fog.
    own::Effects low = e;
    low.height_fog.ramp = {{0, 0, 0}, {0, 0, 0}};
    low.height_fog.curve.fill(1);
    low.height_fog.end = 1;
    low.height_fog.most = 0.5f;
    const std::vector<uint8_t> under = r.show(bright, &low);
    REQUIRE(!under.empty());
    CHECK(near(at(under, 64, 48)[0], shown(0.18f * 2), 3));
    CHECK(apart(show_late(r, bright, low), under) <= 1);
    // A dark place whose fog is as bright as that wall. Without the fog the grid would have nothing of this brightness, and nothing would be pressed.
    own::Effects far = e;
    const float same = 1600 / own::light_scale(noon);      // the fog is in the game's light
    far.fog.ramp = {{same, same, same}, {same, same, same}};
    far.fog.end = 1;
    const std::vector<uint8_t> over = r.show(dark, &far);
    REQUIRE(!over.empty());
    CHECK(near(at(over, 64, 48)[0], shown(0.18f * 4), 3));
    CHECK(near(at(over, 4, 90)[0], shown(0.18f * 4), 3));
    CHECK(apart(show_late(r, dark, far), over) <= 1);
    // The sky has no fog, but the contrast.
    const Image nothing = r.paint(flat(0));
    REQUIRE(nothing);
    r.depth = nothing.view;
    const std::vector<uint8_t> sky = r.show(bright, &far);
    REQUIRE(!sky.empty());
    CHECK(near(at(sky, 64, 48)[0], shown(0.18f * 4), 3));
}

// People in front of the window stay as they are, also in both glows: up to their edge.
NXTEST(local_contrast_leaves_people) {
    Rig r;
    REQUIRE(r.make());
    auto noon = std::make_shared<own::Light>();
    *noon = {{0.6f, 0.8f, 0}, {2000, 2000, 2000}, {400, 400, 400}, {9, 9, 9}};
    r.light = noon;
    own::Effects e;
    e.bloom.strength = 0;
    e.exposure.slope = 0;
    e.exposure.bias = std::log2(100 / 3.14159265f) + 3;    // 100 becomes 0.18
    const auto people = [&](uint32_t from, uint32_t w, uint32_t h) {   // what is packed beside the flag must not count
        return r.paint([from](uint32_t x, uint32_t y) { return Rgb{0, 0, 0, x >= from ? (y & 1 ? 0.6f : 0.9f) : (y & 1 ? 0.1f : 0.49f)}; }, w, h);
    };
    const Image window = r.paint([](uint32_t x, uint32_t) { const float v = x < 64 ? 50.0f : 800.0f; return Rgb{v, v, v}; });
    const Image same = people(90, kW, kH), all = people(0, kW, kH), none = people(kW, kW, kH);
    REQUIRE(window && same && all && none);
    const std::vector<uint8_t> before = r.show(window, &e);
    e.exposure.bright_contrast = 0.5f;
    const std::vector<uint8_t> after = r.show(window, &e);
    REQUIRE(!before.empty() && !after.empty());
    CHECK(at(before, 100, 50)[0] > at(after, 100, 50)[0] + 20);
    r.surface = none.view;
    CHECK(r.show(window, &e) == after);
    r.surface = same.view;
    const std::vector<uint8_t> sharp = r.show(window, &e);
    REQUIRE(!sharp.empty());
    CHECK(apart(show_late(r, window, e), sharp) <= 1);
    for (const uint32_t y : {4u, 5u, 50u, 51u})
        for (const uint32_t x : {20u, 70u, 89u, 90u, 110u}) CHECK_EQ(at(sharp, x, y)[0], at(x < 90 ? after : before, x, y)[0]);
    e.bloom.strength = 1;
    e.bloom.threshold = 0.5f;
    e.soft_glow.amount = 0.5f;
    r.surface = all.view;
    const std::vector<uint8_t> covered = r.show(window, &e);
    r.surface = VK_NULL_HANDLE;
    const std::vector<uint8_t> open = r.show(window, &e);
    e.exposure.bright_contrast = 1;
    const std::vector<uint8_t> off = r.show(window, &e);
    REQUIRE(!covered.empty() && !open.empty() && !off.empty());
    CHECK(covered == off);
    CHECK(at(open, 60, 50)[0] + 3 < at(off, 60, 50)[0]);
}

// The soft glow adds the picture's own light, by its curve, and a little beyond the edges of what is bright.
NXTEST(soft_glow) {
    Rig r;
    REQUIRE(r.make());
    own::Effects e = plain_exposure(), soft = e;
    const Image even = r.paint(flat(0.4f)), half = r.paint([](uint32_t x, uint32_t) { return x < 64 ? Rgb{0, 0, 0} : Rgb{0.4f, 0.4f, 0.4f}; });
    const auto shown = [&](float light) { return srgb(curve(light, e.tone, e.tone.white) / e.tone.white); };
    const std::vector<uint8_t> before = r.show(even, &e);
    soft.soft_glow.amount = 0.5f;
    const std::vector<uint8_t> one = r.show(even, &soft);
    REQUIRE(!before.empty() && !one.empty());
    CHECK(near(at(before, 60, 50)[0], shown(0.4f)) && near(at(one, 60, 50)[0], shown(0.4f + 0.5f * 0.36464f), 2));
    CHECK(near(at(one, 1, 1)[1], at(one, 60, 50)[1]) && near(at(one, kW - 2, kH - 2)[1], at(one, 60, 50)[1]));
    soft.soft_glow.contrast = 2;                           // above the middle it gives more, below it less
    CHECK(near(at(r.show(even, &soft), 60, 50)[0], shown(0.4f + 0.5f * 0.47079f), 2));
    soft.exposure.fixed = 0.25f;                           // it goes by the exposed light
    const std::vector<uint8_t> dim = r.show(even, &soft);
    const float x = 0.1f * (2.37f * 0.1f + 0.24f) / (0.1f * (2.12f * 0.1f + 1.21f) + 0.48f), s = 2 * x;   // 2^(2 - 1) times its root, squared
    CHECK(near(at(dim, 60, 50)[0], shown(0.1f + 0.5f * s * s), 2));
    soft.exposure.fixed = 1;
    soft.soft_glow.contrast = 1;
    const std::vector<uint8_t> edge = r.show(half, &soft);
    CHECK(at(edge, 63, 50)[0] > 5 && at(edge, 60, 50)[0] == 0 && at(edge, 63, 50)[0] < at(edge, 66, 50)[0]);   // four of 360 lines wide
    CHECK(near(at(edge, 100, 50)[0], at(one, 60, 50)[0]));
    CHECK(!r.show(half, &soft, {}, true).empty());         // the split view
    // The bloom sees it: alone neither reaches so far here.
    own::Effects both = soft;
    both.soft_glow.amount = 2;
    const std::vector<uint8_t> glow = r.show(half, &both);
    both.bloom.strength = 1;
    both.bloom.threshold = 0.5f;
    both.bloom.knee = 0;
    const std::vector<uint8_t> with = r.show(half, &both);
    both.soft_glow.amount = 0;
    const std::vector<uint8_t> alone = r.show(half, &both);
    REQUIRE(!glow.empty() && !with.empty() && !alone.empty());
    CHECK(at(with, 60, 50)[0] > 3);
    CHECK(at(alone, 60, 50)[0] == 0 && at(glow, 60, 50)[0] == 0);
}

// It is as wide with many lines as with few, and every point counts: fine bright lines give the same light wherever they lie.
NXTEST(soft_glow_at_any_size) {
    Rig r;
    REQUIRE(r.make());
    own::Effects e = plain_exposure();
    e.soft_glow.amount = 1;
    const auto glow = [&](uint32_t lines, uint32_t period, uint32_t row) {   // beside a bright half, at three distances
        const Image i = r.paint([&](uint32_t x, uint32_t y) { return 2 * x >= lines / 2 && y % period == row ? Rgb{0.6f, 0.6f, 0.6f} : Rgb{0, 0, 0}; }, lines / 2, lines);
        const std::vector<uint8_t> px = r.show(i, &e);
        CHECK(!px.empty());
        if (px.empty()) return std::array<int, 3>{};
        return std::array<int, 3>{at(px, 62, 48)[1], at(px, 61, 48)[1], at(px, 58, 48)[1]};
    };
    const auto close = [](const std::array<int, 3>& a, const std::array<int, 3>& b, int by) {
        const bool ok = std::abs(a[0] - b[0]) <= by && std::abs(a[1] - b[1]) <= by && a[2] == b[2];
        if (!ok) std::printf("      %d %d %d, not %d %d %d\n", a[0], a[1], a[2], b[0], b[1], b[2]);
        return ok;
    };
    const auto wanted = glow(720, 1, 0);
    CHECK(wanted[0] > wanted[1] + 5 && wanted[1] > 5 && wanted[2] == 0);
    for (const uint32_t lines : {360u, 540u, 1080u, 1440u, 2160u}) CHECK(close(glow(lines, 1, 0), wanted, 4));
    e.glow_as_drawn = true;                                // [gfx] own_glow_width = picture: twice the lines, half the width, and the same as with 720
    CHECK(close(glow(720, 1, 0), wanted, 1));
    const auto narrow = glow(1440, 1, 0);
    CHECK(narrow[0] + 5 < wanted[0] && std::abs(narrow[0] - wanted[1]) < std::abs(wanted[0] - wanted[1]) && narrow[1] + 5 < wanted[1] && narrow[2] == 0);
    e.glow_as_drawn = false;
    CHECK(close(glow(1440, 1, 0), wanted, 4));             // changed back while it runs
    for (const uint32_t period : {3u, 6u}) {
        const auto first = glow(360 * period, period, 0);
        CHECK(first[0] > 5);
        for (uint32_t row = 1; row < period; ++row) CHECK(close(glow(360 * period, period, row), first, 1));
    }
}

// The painting: grains of another colour, light that a flat canvas gets less of, and cracks near the borders only.
NXTEST(painting) {
    static VkImageView cracks, canvas;
    Rig r;
    REQUIRE(r.make());
    const Image all = r.paint(flat(1)), even = r.paint([](uint32_t, uint32_t) { return Rgb{0.5f, 0.5f, 1}; }, 16, 16), scene = r.paint(flat(0.3f));
    cracks = all.view;
    canvas = even.view;
    r.texture = [](uint64_t handle) { return handle == 5 ? own::Picture{cracks, VK_NULL_HANDLE, 1} : handle == 6 ? own::Picture{canvas, VK_NULL_HANDLE, 1} : own::Picture{}; };
    own::Effects e = plain_exposure();
    const std::vector<uint8_t> before = r.show(scene, &e);
    auto& p = e.painting;
    p.cracks = 5;
    p.canvas = 6;
    p.grain_amount = p.crack_amount = 0;
    p.light = 3.14159265f;
    p.soft = 0;
    p.tilt = 60;                                           // half of the light falls on a flat canvas
    const auto shown = [&](float light) { return srgb(curve(light, e.tone, e.tone.white) / e.tone.white); };
    const std::vector<uint8_t> half = r.show(scene, &e);
    REQUIRE(!before.empty() && !half.empty());
    CHECK(near(at(half, 60, 50)[0], shown(0.15f), 2) && near(at(half, 3, 3)[1], shown(0.15f), 2));
    p.soft = 1;
    CHECK(r.show(scene, &e) == before);
    p.crack_amount = 1;                                    // the ground alone in the corner, nothing in the middle
    p.ground[0] = p.ground[1] = p.ground[2] = 0.02f;
    const std::vector<uint8_t> old = r.show(scene, &e);
    REQUIRE(!old.empty());
    CHECK(near(at(old, 1, 1)[0], shown(0.02f), 2) && at(old, 64, 48)[0] == at(before, 64, 48)[0]);
    p.crack_amount = 0;
    p.grain_amount = 0.5f;
    const std::vector<uint8_t> grains = r.show(scene, &e);
    REQUIRE(!grains.empty());
    int changed = 0;
    for (size_t i = 0; i < grains.size(); i += 4) changed += grains[i] != before[i] || grains[i + 1] != before[i + 1] || grains[i + 2] != before[i + 2];
    CHECK(changed > kW * kH / 4 && changed < kW * kH * 2 / 5);   // 32 of 100
    p.canvas = 9;                                          // not there now
    CHECK(r.show(scene, &e) == before);
}

// Its canvas and its cracks are as strong, and leave as much light, on a screen with more points than their pictures have.
NXTEST(painting_at_every_size) {
    struct Seen { double mean = 0, spread = 0; } first[2];
    for (const auto& [w, h] : {std::pair{1920u, 1080u}, {2560u, 1440u}, {3840u, 2160u}}) {
        static VkImageView cracks, canvas;
        Rig r;
        REQUIRE(r.make(w, h));
        const auto some = [](uint32_t x, uint32_t y, uint32_t of) {   // 0 to 1, another for every point
            uint32_t n = x * 374761393u + y * 668265263u + of * 2147483647u;
            n = (n ^ (n >> 13)) * 1274126177u;
            return static_cast<float>((n ^ (n >> 16)) & 1023u) / 1023.0f;
        };
        const Image woven = r.paint([&](uint32_t x, uint32_t y) { return Rgb{0.2f + 0.6f * some(x, y, 1), 0.2f + 0.6f * some(x, y, 2), 1}; }, 1920, 1080);
        const Image torn = r.paint([&](uint32_t x, uint32_t y) { return Rgb{some(x, y, 3), 0, 0}; }, 1920, 1080);
        const Image even = r.paint([](uint32_t, uint32_t) { return Rgb{0.5f, 0.5f, 1}; }, 16, 16), scene = r.paint(flat(0.3f), w, h);
        REQUIRE(woven && torn && even && scene);
        r.texture = [](uint64_t handle) { return own::Picture{handle == 5 ? cracks : canvas, VK_NULL_HANDLE, 1}; };
        own::Effects e = plain_exposure();
        auto& p = e.painting;
        p.cracks = 5;
        p.canvas = 6;
        p.grain_amount = 0;
        p.light = 3.14159265f;
        p.soft = 0;
        p.tilt = 45;
        p.crack_start = 9;                                 // no ground shows
        for (int which = 0; which < 2; ++which) {
            cracks = torn.view;
            canvas = which ? even.view : woven.view;
            p.crack_amount = which ? 2.0f : 0.0f;          // deep: the canvas covers what is nearly flat
            const std::vector<uint8_t> out = r.show(scene, &e);
            REQUIRE(out.size() == size_t{w} * h * 4);
            double sum = 0, squares = 0;
            for (size_t i = 0; i < out.size(); i += 4) sum += out[i], squares += double(out[i]) * out[i];
            const double n = double(w) * h, mean = sum / n, spread = std::sqrt(squares / n - mean * mean);
            std::printf("    %s at %u lines: %.2f, spread %.2f\n", which ? "cracks" : "canvas", h, mean, spread);
            if (h == 1080) first[which] = {mean, spread};
            CHECK(spread > 4);
            CHECK(std::abs(mean / first[which].mean - 1) < 0.005 && std::abs(spread / first[which].spread - 1) < 0.02);
        }
    }
}

// An old brown photograph keeps the brightness, and a negative turns it round.
NXTEST(old_photograph_and_negative) {
    Rig r;
    REQUIRE(r.make());
    const Image scene = r.paint(in_scene([](uint32_t x, uint32_t) { return x < 42 ? Rgb{0, 0, 0} : x < 84 ? Rgb{0.4f, 0.4f, 0.4f} : Rgb{0.1f, 0.2f, 0.9f}; }));
    own::Effects e = plain_exposure(), brown = e, bare = e;
    const std::vector<uint8_t> before = r.show(scene, &e);
    brown.old_photo.on = true;
    const std::vector<uint8_t> b = r.show(scene, &brown);
    REQUIRE(!before.empty() && !b.empty());
    for (const uint32_t x : {60u, 110u}) CHECK(at(b, x, 50)[0] > at(b, x, 50)[1] + 5 && at(b, x, 50)[1] > at(b, x, 50)[2] + 5);
    bare.old_photo.on = true;
    bare.old_photo.blue = bare.old_photo.red = bare.old_photo.tint_amount = 0;
    bare.old_photo.amount = 1;
    const std::vector<uint8_t> g = r.show(scene, &bare);
    CHECK(near(at(g, 60, 50)[0], at(before, 60, 50)[0]) && near(at(g, 110, 50)[0], at(g, 110, 50)[2], 1));

    own::Effects turned = e;
    turned.negative.amount = 1;
    const std::vector<uint8_t> n = r.show(scene, &turned);
    REQUIRE(!n.empty());
    CHECK_EQ(at(n, 20, 50)[1], 255);
    const float shown = curve(0.4f, e.tone, e.tone.white) / e.tone.white;
    CHECK(near(at(n, 60, 50)[1], srgb(std::pow(1 - std::pow(shown, 1 / 2.2f), 2.2f)), 2));
    turned.negative.amount = 0.5f;
    CHECK(near(at(r.show(scene, &turned), 20, 50)[1], srgb(0.5f), 2));
    turned.negative.amount = 0;
    CHECK(r.show(scene, &turned) == before);
}

// A program without the looks of few scenes draws the last step where there is none of them. It has to give the same picture.
NXTEST(plain_last_step) {
    Rig r;
    REQUIRE(r.make());
    const Image scene = r.paint(in_scene([](uint32_t x, uint32_t y) { return Rgb{x * 0.01f, y * 0.02f, x < 64 ? 0.3f : 2.0f}; }));
    own::Effects e = plain_exposure();
    e.bloom.strength = 0.3f;
    own::Effects all = e;
    all.negative.amount = 1e-30f;                          // changes nothing, but the program with all of them has to draw it
    for (const Encoding encoding : {Encoding::Srgb, Encoding::Linear, Encoding::Pq}) {
        own::Output out;
        out.encoding = encoding;
        const std::vector<uint8_t> plain = r.show(scene, &e, out);
        CHECK(r.fin.plain());
        const std::vector<uint8_t> full = r.show(scene, &all, out);
        CHECK(!r.fin.plain());
        REQUIRE(!plain.empty() && plain.size() == full.size());
        int off_by = 0;
        for (size_t i = 0; i < plain.size(); ++i) off_by = std::max(off_by, std::abs(plain[i] - full[i]));
        CHECK(off_by <= 1);
    }
    own::Effects with = e;
    with.grade.on = true;
    CHECK(!r.show(scene, &with).empty() && !r.fin.plain());
    with = e;
    with.old_photo.on = true;
    CHECK(!r.show(scene, &with).empty() && !r.fin.plain());
}

NXTEST(exposure) {
    Rig r;
    REQUIRE(r.make());
    r.ask_people = true;
    own::Effects e;
    e.bloom.strength = 0;
    e.exposure.target = 0.18f;
    e.exposure.low = 0;
    e.exposure.high = 1;
    e.exposure.min_ev = -30;
    e.exposure.max_ev = 30;
    // Any unit of light gives the same picture. A quarter stop is one step of the histogram, so half of it is the largest error.
    const float want = srgb(curve(0.18f, e.tone, e.tone.white) / e.tone.white);
    for (const float light : {0.002f, 0.18f, 1.0f, 900.0f}) {
        Rig fresh;
        REQUIRE(fresh.make());
        const std::vector<uint8_t> px = fresh.show(fresh.paint(flat(light)), &e);
        REQUIRE(!px.empty());
        CHECK(near(at(px, 60, 50)[0], want, 7));
    }
    // A colour counts as much as the scene's space, BT.2020, says. 1.09 lies in the middle of a step of the histogram.
    float seen[3] = {};
    for (int k = 0; k < 3; ++k) {
        Rig fresh;
        REQUIRE(fresh.make());
        fresh.ask_people = true;
        const Rgb colours[3] = {{1.09f, 1.09f, 1.09f}, {1.09f / 0.2627f, 0, 0}, {0, 0, 1.09f / 0.0593f}};
        REQUIRE(!fresh.show(fresh.paint(flat(1)), &e).empty() && fresh.exposure > 0);
        ++e.exposure.starts;
        REQUIRE(!fresh.show(fresh.paint([&](uint32_t, uint32_t) { return colours[k]; }), &e).empty());
        seen[k] = fresh.exposure;
    }
    CHECK(std::abs(std::log2(seen[1] / seen[0])) < 0.1f && std::abs(std::log2(seen[2] / seen[0])) < 0.1f);
    // NaN does not count. Black does, as the lowest brightness the game tells apart: EV -11.64, 14.64 stops under its 1, which is pi here.
    r.light = std::make_shared<const own::Light>();
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const std::vector<uint8_t> holes = r.show(r.paint([&](uint32_t x, uint32_t y) {
        if (x < 40) return Rgb{0, 0, 0};
        return x < 50 && y < 9 ? Rgb{nan, nan, nan} : Rgb{5, 5, 5};
    }), &e);
    REQUIRE(!holes.empty());
    const float with_black = r.exposure;
    Rig other;
    REQUIRE(other.make());
    other.light = r.light;
    other.ask_people = true;
    REQUIRE(!other.show(other.paint(flat(5)), &e).empty());
    const float black = 40.0f / kW * (std::log2(5.0f / 3.14159265f) + 14.64386f);   // stops: its share of the picture times how far it lies under the rest
    CHECK(std::abs(std::log2(with_black / other.exposure) - black) < 0.2f);
    r.light = nullptr;
    CHECK_EQ(at(holes, 10, 50)[0], 0);

    // A brighter place: at speed 0 the eye stays as it was, and a very fast one is there at once. Then back into the dark.
    const Image bright = r.paint(flat(40)), dark = r.paint(flat(5));
    ++e.exposure.starts;
    REQUIRE(!r.show(dark, &e).empty());
    e.exposure.brighter_speed = e.exposure.darker_speed = 0;
    CHECK(near(at(r.show(bright, &e, {}, false, 3), 60, 50)[0], srgb(curve(1.44f, e.tone, e.tone.white) / e.tone.white), 7));   // eight times too bright
    e.exposure.brighter_speed = 1e6f;
    CHECK(near(at(r.show(bright, &e, {}, false, 3), 60, 50)[0], want, 7));
    CHECK(at(r.show(dark, &e, {}, false, 3), 60, 50)[0] < 60);
    e.exposure.darker_speed = 1e6f;
    CHECK(near(at(r.show(dark, &e, {}, false, 3), 60, 50)[0], want, 7));

    // The limits, which are in the game's units of light, and the offset, in stops. A limit three stops below shows it three stops brighter.
    e.exposure.max_ev = std::log2(5.0f * 2300 / 3.14159265f / 0.125f) - 3;
    CHECK(near(at(r.show(dark, &e), 60, 50)[0], srgb(curve(1.44f, e.tone, e.tone.white) / e.tone.white), 7));
    e.exposure.max_ev = 30;
    e.exposure.offset = 1;
    CHECK(near(at(r.show(dark, &e), 60, 50)[0], srgb(curve(0.09f, e.tone, e.tone.white) / e.tone.white), 7));
}

NXTEST(exposure_from_light) {
    Rig r;
    REQUIRE(r.make());
    auto noon = std::make_shared<own::Light>(), dusk = std::make_shared<own::Light>();
    *noon = {{0.6f, 0.8f, 0}, {2000, 2000, 2000}, {400, 400, 400}, {9, 9, 9}};
    *dusk = {{0.6f, 0.8f, 0}, {200, 200, 200}, {40, 40, 40}, {9, 9, 9}};
    own::Effects e;
    e.bloom.strength = 0;
    e.exposure.by_light = true;
    e.exposure.brighter_speed = e.exposure.darker_speed = 0;
    // Grey level ground becomes 0.18, whatever else is in the picture.
    const auto ground = [&](const own::Light& l) { return 0.18f * (l.sun_color[0] * 0.8f + l.sky_color[0]); };
    const auto shown = [&](float light) { return srgb(curve(light, e.tone, e.tone.white) / e.tone.white); };
    // The meter cuts the light down to one of 254 steps, so the picture is up to a step brighter.
    const auto metered = [&](const own::Light& l) {
        const float step = (e.exposure.lift_to - e.exposure.lift_from) / 254, at = (std::log2(ground(l) / 3.14159265f) + 3 - e.exposure.lift_from) / step;
        return 0.18f * std::exp2((at - std::floor(at)) * step);
    };
    const Image a = r.paint([&](uint32_t x, uint32_t) { const float v = x < 32 ? ground(*noon) : x < 64 ? ground(*dusk) : 60000; return Rgb{v, v, v}; });
    r.light = noon;
    CHECK(near(at(r.show(a, &e), 16, 50)[0], shown(metered(*noon)), 2));
    r.light = dusk;
    CHECK(near(at(r.show(a, &e), 16, 50)[0], shown(metered(*noon)), 2));    // speed 0: the eye stays as it was
    e.exposure.brighter_speed = e.exposure.darker_speed = 1e6f;
    CHECK(near(at(r.show(a, &e), 48, 50)[0], shown(metered(*dusk)), 2));
    // A curve that lifts what is above EV 0 by a stop, and lowers what is below it by one.
    e.exposure.lift = {-1, -1, 1, 1};
    e.exposure.lift_from = -20;
    e.exposure.lift_to = 20;
    CHECK(near(at(r.show(a, &e), 48, 50)[0], shown(2 * metered(*dusk)), 2));
    e.exposure.lift.clear();
    // Another view starts anew.
    r.light = noon;
    e.exposure.brighter_speed = e.exposure.darker_speed = 0;
    e.view = 7;
    CHECK(near(at(r.show(a, &e), 16, 50)[0], shown(metered(*noon)), 2));

    // The game can set the EV: no slope, and nothing is measured, from the first frame on. The bloom goes by the same exposure.
    own::Effects fixed = e;
    fixed.exposure.slope = 0;
    fixed.exposure.bias = std::log2(ground(*noon) / 3.14159265f) + 3;
    const Image black = r.paint(flat(0));
    r.show(black, &fixed);
    CHECK(near(at(r.show(a, &fixed), 16, 50)[0], shown(0.18f), 2));
    fixed.exposure.offset = 1;
    CHECK(near(at(r.show(a, &fixed), 16, 50)[0], shown(0.09f), 2));
    fixed.exposure.offset = 0;
    const auto spot = [](uint32_t x, uint32_t y) { const float v = x >= 28 && x < 36 && y >= 40 && y < 48 ? 60000.0f : 200.0f; return Rgb{v, v, v}; };
    const Image lamp = r.paint(spot);
    const std::vector<uint8_t> none = r.show(lamp, &fixed);
    fixed.bloom.strength = 0.125f;
    const std::vector<uint8_t> glow = r.show(lamp, &fixed);
    fixed.bloom.threshold = 1000;             // above the exposed lamp, below the lamp as it is
    const std::vector<uint8_t> high = r.show(lamp, &fixed);
    REQUIRE(!none.empty() && !glow.empty() && !high.empty());
    CHECK(at(glow, 32, 34)[0] > at(none, 32, 34)[0] + 20 && at(high, 32, 34)[0] == at(none, 32, 34)[0]);
    // Back to the picture's brightness: what was measured before the EV was set does not count.
    own::Effects by_picture = e;
    by_picture.exposure.by_light = false;
    by_picture.exposure.target = 0.18f;
    by_picture.exposure.low = 0;
    by_picture.exposure.high = 1;
    r.show(r.paint(flat(20000)), &by_picture);
    r.show(a, &fixed);
    CHECK(near(at(r.show(r.paint(flat(100)), &by_picture), 60, 50)[0], shown(0.18f), 7));
}

// People get a factor on top of the place's exposure, whichever way that is found, and the place looks the same with and without it.
NXTEST(exposure_for_people) {
    Rig r;
    REQUIRE(r.make());
    r.ask_people = true;
    const auto is = [&](float want) { return std::abs(r.people - want) < want * 0.01f; };
    own::Effects e;
    e.bloom.strength = 0;
    auto& people = e.exposure.people;
    e.exposure.slope = people.slope = 0;       // set
    e.exposure.bias = people.bias = -1;
    e.exposure.offset = 0.5f;
    const Image grey = r.paint(flat(5));
    const std::vector<uint8_t> alone = r.show(grey, &e);
    CHECK_EQ(r.people, 1.0f);
    people.on = true;
    people.offset = -1;                        // half a stop darker for the place, a stop brighter for them
    CHECK(r.show(grey, &e) == alone);
    CHECK(is(std::exp2(1.5f)));

    e.exposure.slope = people.slope = 1;       // by the light in the open
    e.exposure.bias = people.bias = e.exposure.offset = people.offset = 0;
    e.exposure.by_light = true;
    e.exposure.lift = {-2, -2};
    people.lift = {-0.5f, -0.5f};
    e.exposure.brighter_speed = e.exposure.darker_speed = 0;
    auto noon = std::make_shared<own::Light>();
    *noon = {{0.6f, 0.8f, 0}, {2000, 2000, 2000}, {400, 400, 400}, {9, 9, 9}};
    r.light = noon;
    r.show(grey, &e);
    CHECK(is(std::exp2(1.5f)));                // the place is two stops darker than grey, they are half a stop
    people.lift = {1, 1};
    r.show(grey, &e);
    CHECK(is(std::exp2(1.5f)));                // the eye stays
    e.exposure.darker_speed = e.exposure.brighter_speed = 1e6f;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    r.show(grey, &e);
    CHECK(is(8));
    people.max_ev = -20;                       // their own limit
    people.min_ev = -30;
    r.show(grey, &e);
    CHECK(r.people > 1000);

    r.light = nullptr;                         // by the picture
    e.exposure.by_light = false;
    e.exposure.min_ev = people.min_ev = -30;
    e.exposure.max_ev = people.max_ev = 30;
    people.offset = 1;
    const std::vector<uint8_t> with = r.show(grey, &e);
    CHECK(is(0.5f));
    people.on = false;
    const std::vector<uint8_t> without = r.show(grey, &e);
    CHECK(is(1));
    CHECK(near(at(with, 60, 50)[0], at(without, 60, 50)[0]));
}

// The game's eye begins anew in a picture that ours does not draw, and then the place gets another curve. Ours has to begin with the first one: its clock may stand.
NXTEST(exposure_began_unseen) {
    Rig r;
    REQUIRE(r.make());
    r.ask_people = true;
    r.light = std::make_shared<own::Light>();
    const Image grey = r.paint(flat(5));
    own::Effects first;
    first.bloom.strength = 0;
    first.exposure.by_light = first.exposure.people.on = true;
    first.exposure.lift = {1.5f, 1.5f};
    first.exposure.people.lift = {1, 1};
    first.exposure.clock = 20;
    first.exposure.starts = 1;
    own::Effects then = first;
    then.exposure.lift = {1.05f, 1.05f};
    struct Seen { float place, people; };
    const auto show = [&](own::Effects& e, uint32_t starts, double clock) {
        e.exposure.starts = starts;
        e.exposure.clock = clock;
        r.show(grey, &e);
        return Seen{std::log2(r.exposure), std::log2(r.exposure * r.people)};
    };
    uint32_t starts = 1;
    const auto same = [](const Seen& a, const Seen& b) { return std::abs(a.place - b.place) < 2e-3f && std::abs(a.people - b.people) < 2e-3f; };
    const Seen goal = show(then, ++starts, 20);
    for (const double went : {0.0, 0.1, 0.3, 60.0}) {
        const Seen begun = show(first, ++starts, 20), right = show(then, starts, 20 + went);   // ours drew both
        CHECK(std::abs(goal.place - begun.place + 0.45f) < 2e-3f && std::abs(goal.people - begun.people) < 2e-3f);   // .73 of the light for the place
        CHECK(went > 0 || same(right, begun));
        CHECK(went < 60 || same(right, goal));
        auto unseen = then;
        unseen.eye_began = std::make_shared<own::Exposure>(first.exposure);
        CHECK(same(show(unseen, ++starts, 20 + went), right));
        CHECK(same(show(unseen, starts, 20 + went), right));          // once only
        // A clock that went back or is not known, or an exposure that was set: nothing to go on from.
        CHECK(same(show(unseen, ++starts, 19), goal) && same(show(unseen, ++starts, -1), goal));
        auto set = first.exposure;
        set.slope = 0;
        unseen.eye_began = std::make_shared<own::Exposure>(set);
        CHECK(same(show(unseen, ++starts, 20 + went), goal));
        // It looked at a place without any light, of which nothing is known: neither.
        const auto lit = r.light;
        auto sun = std::make_shared<own::Light>();
        for (int i = 0; i < 3; ++i) sun->sky_color[i] = sun->ground_color[i] = 0;
        r.light = sun;
        const Seen by_sun = show(then, ++starts, 20);
        set = first.exposure;
        set.alternate_probe = true;
        set.visibility_floor = 0;
        unseen.eye_began = std::make_shared<own::Exposure>(set);
        CHECK(same(show(unseen, ++starts, 20 + went), by_sun));
        r.light = lit;
    }
}

// A cut starts the eye anew at the light of that picture. Some films give a new shot its sun a sixtieth of a second later: at 30 pictures in a second it depends
// on the clock whether both come in one picture or the sun in the next one, and then the picture flares and the eye goes to the new light at its own speed.
NXTEST(sun_comes_after_the_cut) {
    Rig r;
    REQUIRE(r.make());
    r.ask_people = true;
    const Image grey = r.paint(flat(5));
    own::Effects e;
    e.bloom.strength = 0;
    e.exposure.by_light = true;
    e.exposure.min_ev = -30;
    e.exposure.max_ev = 30;
    e.exposure.brighter_speed = 7.2f;
    e.exposure.darker_speed = 8;
    const auto sun = [](float strength) {
        auto l = std::make_shared<own::Light>();
        for (int i = 0; i < 3; ++i) {
            l->sun_color[i] = strength;
            l->sky_color[i] = l->ground_color[i] = 0;
        }
        return l;
    };
    const auto before = sun(20), after = sun(40);
    constexpr double kStep = 1 / 30.0;
    const auto show = [&](const std::shared_ptr<own::Light>& l, uint32_t starts, int picture) {
        r.light = l;
        e.exposure.starts = starts;
        e.exposure.clock = 20 + kStep * picture;
        r.show(grey, &e);
        return std::log2(r.exposure);
    };
    const float old_shot = show(before, 1, 0), new_shot = show(after, 2, 0);
    CHECK(std::abs(old_shot - new_shot - 1) < 0.11f);           // twice the sun, to a step of the measure
    for (int i = 1; i < 4; ++i) CHECK(std::abs(show(after, 2, i) - new_shot) < 1e-3f);   // both in one picture: no flare
    CHECK(std::abs(show(before, 3, 0) - old_shot) < 1e-3f);
    for (int i = 1; i < 9; ++i) {
        const float left = std::exp(-7.2f * static_cast<float>(kStep) * static_cast<float>(i));
        CHECK(std::abs(show(after, 3, i) - (new_shot + (old_shot - new_shot) * left)) < 3e-3f);
    }
}

// Near its end the way to a new brightness goes on evenly, and ends: 0.15 stops in a second of the game's clock.
NXTEST(exposure_arrives) {
    Rig r;
    REQUIRE(r.make());
    r.ask_people = true;
    own::Effects e;
    e.bloom.strength = 0;
    e.exposure.min_ev = -30;
    e.exposure.max_ev = 30;
    e.exposure.low = 0;
    e.exposure.high = 1;
    // A tenth of a stop: two fifths of the picture go to the next of the quarter stops that the measure by the picture tells apart.
    const Image grey = r.paint(flat(5)), lighter = r.paint([](uint32_t x, uint32_t) { const float v = x < kW * 2 / 5 ? 5.95f : 5.0f; return Rgb{v, v, v}; });
    auto light = std::make_shared<own::Light>(), more = std::make_shared<own::Light>();
    for (int i = 0; i < 3; ++i) {
        more->sun_color[i] *= 1.072f;
        more->sky_color[i] *= 1.072f;
    }
    for (const bool by_light : {false, true}) {
        e.exposure.by_light = by_light;
        const auto show = [&](bool second) {
            r.light = !by_light ? nullptr : second ? more : light;
            r.show(second ? lighter : grey, &e);
            return r.exposure;
        };
        ++e.exposure.starts;
        const float goal = show(true);
        ++e.exposure.starts;
        const float start = show(false);
        CHECK(goal > 0 && start > goal * 1.04f);
        // The frames take no time here: the game's clock counts. A share of the way alone would leave more than half of it after the last one.
        e.exposure.step = 1 / 30.0f;
        for (int i = 0; i < 10; ++i) show(true);
        CHECK(r.exposure > goal * 1.02f && r.exposure < start * 0.99f);
        for (int i = 0; i < 15; ++i) show(true);
        CHECK(std::abs(r.exposure - goal) < goal * 1e-3f);
        e.exposure.step = -1;
    }
}

// The eye goes on by the game's clock. Where that is not known, by ours with the same limits: a long frame counts as four of the game's, and after a pause
// the eye goes on from where it was, with a step of two.
std::chrono::steady_clock::time_point g_now;
NXTEST(exposure_after_a_pause) {
    g_now = std::chrono::steady_clock::time_point(std::chrono::hours(1));
    Rig r([] { return g_now; });
    REQUIRE(r.make());
    own::Effects e;
    e.bloom.strength = 0;
    e.exposure.target = 0.18f;
    e.exposure.low = 0;
    e.exposure.high = 1;
    e.exposure.min_ev = -30;
    e.exposure.max_ev = 30;
    e.exposure.brighter_speed = e.exposure.darker_speed = 0;
    const float want = srgb(curve(0.18f, e.tone, e.tone.white) / e.tone.white);
    const Image dark = r.paint(flat(0.5f)), bright = r.paint(flat(400)), black = r.paint(flat(0));
    CHECK(near(at(r.show(dark, &e), 60, 50)[0], want, 7));
    r.ask_people = true;                                         // the exposures as numbers
    own::Effects eye = e;
    eye.exposure.brighter_speed = eye.exposure.darker_speed = 5;
    const auto first = [&](const Image& of) {
        eye.exposure.starts = ++e.exposure.starts;
        r.show(of, &eye);
        return r.exposure;
    };
    const float whole = std::log2(first(dark) / first(bright));
    CHECK(whole > 5);
    constexpr float kFrame = 1 / 59.94f;
    struct Step { int ms; float told, counts; };
    for (const Step& s : {Step{16, -1, 0.016f}, {200, -1, 4 * kFrame}, {300, -1, 2 * kFrame}, {5000, -1, 2 * kFrame}, {5000, 0, 0}, {5000, 0.05f, 0.05f}, {0, 0.03f, 0.03f}}) {
        eye.exposure.step = -1;
        const float from = first(dark);
        g_now += std::chrono::milliseconds(s.ms);
        eye.exposure.step = s.told;
        r.show(bright, &eye);
        CHECK(std::abs(std::log2(from / r.exposure) / whole - (1 - std::exp(-5 * s.counts))) < 0.005f);
    }
    // The sum over all pictures of a view: what went by while ours was not drawn counts, nothing in a pause, and `step` where the sum went back.
    struct Sum { double to; float counts; };
    for (const Sum& s : {Sum{100.02, 0.02f}, {100.3, 0.3f}, {130, 30}, {100, 0}, {99, 0.02f}, {-1, 0.02f}}) {
        eye.exposure.step = 0.02f;
        eye.exposure.clock = 100;
        const float from = first(dark);
        g_now += std::chrono::seconds(7);
        eye.exposure.clock = s.to;
        r.show(bright, &eye);
        CHECK(std::abs(std::log2(from / r.exposure) / whole - (1 - std::exp(-5 * s.counts))) < 0.005f);
    }
    r.ask_people = false;

    // The game can ask for the new brightness at once. That holds when the first frame with it is a black one, too.
    ++e.exposure.starts;
    r.show(black, &e);
    CHECK(near(at(r.show(dark, &e), 60, 50)[0], want, 7));
    CHECK(at(r.show(bright, &e), 60, 50)[0] > want + 30);        // and the eye stays from then on

    // The split view of a small picture: the half that is not ours has no part in it.
    e.view = 1;
    const Image halves = r.paint([](uint32_t x, uint32_t) { return x < 8 ? Rgb{2, 2, 2} : Rgb{60000, 60000, 60000}; }, 16, 12);
    CHECK(near(at(r.show(halves, &e, {}, true), 20, 50)[0], want, 7));
}

NXTEST(bloom_limits) {
    Rig r;
    REQUIRE(r.make());
    own::Effects e;                           // with the measured exposure
    e.bloom.strength = 100;
    e.bloom.threshold = 0;
    e.exposure.min_ev = e.exposure.max_ev = -30;
    // As bright as it can be everywhere, with bad pixels: white, and no hole or colour from a sum that is not a number.
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const Image scene = r.paint([&](uint32_t x, uint32_t y) { return x == 50 && y == 50 ? Rgb{nan, nan, nan} : Rgb{65504, 65504, 65504}; });
    for (const Encoding encoding : {Encoding::Srgb, Encoding::Pq, Encoding::Linear}) {
        own::Output out;
        out.encoding = encoding;
        const std::vector<uint8_t> px = r.show(scene, &e, out, false, 2);
        REQUIRE(!px.empty());
        int least = 255;
        for (size_t i = 0; i < px.size(); ++i)
            if (i % 4 != 3) least = std::min<int>(least, px[i]);

        CHECK(least > 150);
    }
    // A knee wider than the threshold does not make the dark glow.
    own::Effects wide = plain_exposure(), none = plain_exposure();
    wide.bloom.strength = 1;
    wide.bloom.threshold = 0.5f;
    wide.bloom.knee = 10;
    const Image dark = r.paint([](uint32_t x, uint32_t) { return x < 64 ? Rgb{0.001f, 0.001f, 0.001f} : Rgb{0.01f, 0.01f, 0.01f}; });
    const std::vector<uint8_t> a = r.show(dark, &wide), b = r.show(dark, &none);
    REQUIRE(!a.empty() && !b.empty());
    CHECK(near(at(a, 20, 20)[0], at(b, 20, 20)[0]) && near(at(a, 100, 20)[0], at(b, 100, 20)[0]));
    // A curve whose straight part goes up to the top: its other branches do not disturb it.
    own::Effects steep = plain_exposure();
    steep.tone.length = 1;
    const std::vector<uint8_t> c = r.show(r.paint([](uint32_t x, uint32_t) { const float v = x < 64 ? 0.4f : 60000.0f; return Rgb{v, v, v}; }), &steep);
    REQUIRE(!c.empty());
    CHECK(near(at(c, 20, 20)[0], srgb(0.4f / steep.tone.white), 2));
    CHECK_EQ(at(c, 100, 20)[0], 255);
}

// Above 1440 lines the bloom keeps its share of the picture, and it is even: a thin bright line gives the same light in whichever row it is. That is without
// the threshold: it is taken off the mean, as with fewer lines, so what is hardly above it does depend on how a line falls into the points.
NXTEST(bloom_at_any_size) {
    Rig r;
    REQUIRE(r.make());
    own::Effects e = plain_exposure();
    e.bloom.strength = 1;
    e.bloom.threshold = 0.1f;
    e.bloom.knee = 0;
    const auto glow = [&](uint32_t lines, uint32_t period, uint32_t row) {   // beside a bright half, at three distances
        const Image i = r.paint([&](uint32_t x, uint32_t y) { return 2 * x >= lines / 2 && y % period == row ? Rgb{0.8f, 0.8f, 0.8f} : Rgb{0, 0, 0}; }, lines / 2, lines);
        const std::vector<uint8_t> px = r.show(i, &e);
        CHECK(!px.empty());
        if (px.empty()) return std::array<int, 3>{};
        return std::array<int, 3>{at(px, 62, 48)[1], at(px, 60, 48)[1], at(px, 57, 48)[1]};
    };
    const auto close = [](const std::array<int, 3>& a, const std::array<int, 3>& b, int by) {
        const bool ok = std::abs(a[0] - b[0]) <= by && std::abs(a[1] - b[1]) <= by && std::abs(a[2] - b[2]) <= by;
        if (!ok) std::printf("      %d %d %d, not %d %d %d\n", a[0], a[1], a[2], b[0], b[1], b[2]);
        return ok;
    };
    const auto wanted = glow(1440, 1, 0);
    CHECK(wanted[0] > wanted[1] + 5 && wanted[1] > wanted[2] + 5 && wanted[2] > 5);
    for (const uint32_t lines : {1800u, 2160u, 2880u}) CHECK(close(glow(lines, 1, 0), wanted, 4));
    e.glow_as_drawn = true;                                // [gfx] own_glow_width = picture: a number of pixels of any picture
    CHECK(glow(1440, 1, 0) == wanted);
    const auto narrow = glow(2880, 1, 0);
    CHECK(narrow[0] + 3 < wanted[0] && narrow[1] + 3 < wanted[1] && narrow[2] + 3 < wanted[2]);
    CHECK(std::abs(narrow[0] - wanted[1]) < 12);           // 1.5 of 128 columns from the edge, and 3.5 with half the lines
    e.glow_as_drawn = false;
    CHECK(close(glow(2880, 1, 0), wanted, 4));
    const auto hand = glow(1080, 1, 0);                    // fewer lines: a number of pixels, as on the console in the hand
    CHECK(hand[1] > wanted[1] + 3 && hand[2] > wanted[2] + 3);
    e.bloom.threshold = 0;
    const auto first = glow(2160, 3, 0);
    CHECK(first[0] > 5);
    for (uint32_t row = 1; row < 3; ++row) CHECK(close(glow(2160, 3, row), first, 2));
    const auto sixteen_to_ten = glow(2400, 5, 0);          // 5 pixels to 3 points: with one read to a point some would count twice as much as others
    CHECK(sixteen_to_ten[0] > 5);
    for (uint32_t row = 1; row < 5; ++row) CHECK(close(glow(2400, 5, row), sixteen_to_ten, 2));
    // The number of points is rounded, so here it is not quite 3 pixels to 2 across, as at 5120x2160. Thin columns, beside them in the dark.
    const auto across = [&](uint32_t column) {
        const Image i = r.paint([&](uint32_t x, uint32_t) { return x < 360 && x % 3 == column ? Rgb{0.8f, 0.8f, 0.8f} : Rgb{0, 0, 0}; }, 1081, 2160);
        const std::vector<uint8_t> px = r.show(i, &e);
        CHECK(!px.empty());
        return px.empty() ? std::array<int, 3>{} : std::array<int, 3>{at(px, 44, 48)[1], at(px, 46, 48)[1], at(px, 49, 48)[1]};
    };
    const auto left = across(0);
    CHECK(left[0] > 5);
    for (uint32_t column = 1; column < 3; ++column) CHECK(close(across(column), left, 2));
    // The first small picture is 651 wide, so the next has no exact half of it: columns of one of its points, every other one, up to the middle.
    const auto odd = [&](uint32_t which) {
        const Image i = r.paint([&](uint32_t x, uint32_t) { return x < 648 && x / 2 % 2 == which ? Rgb{0.8f, 0.8f, 0.8f} : Rgb{0, 0, 0}; }, 1302, 1440);
        const std::vector<uint8_t> px = r.show(i, &e);
        CHECK(!px.empty());
        return px.empty() ? std::array<int, 3>{} : std::array<int, 3>{at(px, 66, 48)[1], at(px, 68, 48)[1], at(px, 71, 48)[1]};
    };
    const auto even = odd(0);
    CHECK(even[1] > 5);
    CHECK(close(odd(1), even, 8));             // these end a point nearer to where it is measured
}

// The levels of the bloom are joined by the larger value, by the same steps on the CPU: a wide bright place gets its own light above the threshold
// once, whatever the number of levels; a small lamp keeps its middle, which the blur alone would make dim; what is black beside them gets their light; and
// between thin stripes the smaller level counts in full.
// The levels hold six bits of red and green and five of blue. Vulkan leaves to the card whether it rounds them or cuts them off, and cut off in each
// draw they lose up to a tenth of the light. So the steps are done twice, with whole numbers and cut off, and the picture has to lie between the two.
NXTEST(bloom_of_wide_places) {
    Rig r;
    REQUIRE(r.make());
    constexpr int kAcross = 128, kDown = 96, kLevels = 4;
    own::Effects with = plain_exposure(), without = plain_exposure();
    with.bloom.strength = 0.125f;
    with.tone.wide = without.tone.wide = false;                                      // each colour by itself: no other one moves its limits
    const float threshold = with.bloom.threshold * with.tone.white, knee = threshold * with.bloom.knee;
    const auto scene = [&](uint32_t x, uint32_t y) {
        if (x < 60 || (x >= 80 && y >= 64 && x / 2 % 2 == 0)) return Rgb{0.5f * threshold, threshold, 3 * threshold};   // a stripe is a point wide in the first level
        return x >= 96 && x < 98 && y >= 40 && y < 42 ? Rgb{40, 20, 10} : Rgb{0, 0, 0};
    };
    struct Level {
        int w, h;
        std::vector<std::array<float, 3>> v;
        Level(int w, int h) : w(w), h(h), v(size_t(w) * h) {}
        std::array<float, 3>& at(int x, int y) { return v[size_t(y) * w + x]; }
        float of(int x, int y, int k) {            // all around is black, or, as it was once, as the last points are
            if (x < 0 || y < 0 || x >= w || y >= h) return edge ? at(std::clamp(x, 0, w - 1), std::clamp(y, 0, h - 1))[k] : 0;
            return at(x, y)[k];
        }
        bool edge = false;
        float read(float x, float y, int k) {      // between the points, in points
            const float fx = std::floor(x), fy = std::floor(y), a = x - fx, b = y - fy;
            const int i = int(fx), j = int(fy);
            return (of(i, j, k) * (1 - a) + of(i + 1, j, k) * a) * (1 - b) + (of(i, j + 1, k) * (1 - a) + of(i + 1, j + 1, k) * a) * b;
        }
    };
    const auto cut_off = [](Level& a) {                                              // what an image of 11, 11 and 10 bits holds of it
        for (std::array<float, 3>& c : a.v)
            for (int k = 0; k < 3; ++k) {
                const float step = std::exp2(std::max(std::floor(std::log2(std::max(c[k], 1e-9f))), -14.0f) - (k == 2 ? 5 : 6));
                c[k] = std::floor(c[k] / step) * step;
            }
    };
    const auto blurred = [](Level& from, bool down) {
        constexpr float kWeight[5] = {0.2270270f, 0.1945946f, 0.1216216f, 0.0540541f, 0.0162162f};   // nine points in a row
        Level to(from.w, from.h);
        to.edge = from.edge;
        for (int y = 0; y < to.h; ++y)
            for (int x = 0; x < to.w; ++x)
                for (int n = -4; n <= 4; ++n)
                    for (int k = 0; k < 3; ++k) to.at(x, y)[k] += kWeight[std::abs(n)] * (down ? from.of(x, y + n, k) : from.of(x + n, y, k));
        return to;
    };
    const auto larger = [&](Level& a, Level& b, bool cut) {   // b can be half the size
        const float size = float(b.w) / float(a.w);
        Level c(a.w, a.h);
        for (int y = 0; y < a.h; ++y)
            for (int x = 0; x < a.w; ++x)
                for (int k = 0; k < 3; ++k) c.at(x, y)[k] = b.read((x + 0.5f) * size - 0.5f, (y + 0.5f) * size - 0.5f, k);
        if (cut) cut_off(c);
        for (size_t i = 0; i < a.v.size(); ++i)
            for (int k = 0; k < 3; ++k) a.v[i][k] = std::max(a.v[i][k], c.v[i][k]);
    };
    float before = 0, alone = 0;                                                     // the lamp's middle: what the level was, and only the blur
    // not keep: a level's own light is gone once it is blurred; edge: the last points go on outside the picture
    const auto levels = [&](bool cut, bool keep, bool edge = false) {
        std::vector<Level> l;
        for (int i = 0; i < kLevels; ++i) {
            Level& to = l.emplace_back(kAcross >> (i + 1), kDown >> (i + 1));
            to.edge = edge;
            for (int y = 0; y < to.h; ++y)
                for (int x = 0; x < to.w; ++x)
                    for (int n = 0; n < 4; ++n) {
                        const int u = 2 * x + (n & 1), w = 2 * y + (n >> 1);
                        std::array<float, 3> c;
                        if (i) c = l[i - 1].at(u, w);
                        else {
                            const Rgb s = scene(u, w);
                            const float top = std::max({s.r, s.g, s.b}), soft = std::clamp(top - threshold + knee, 0.0f, 2 * knee);
                            const float part = std::max(soft * soft / (4 * knee), top - threshold) / std::max(top, 1e-5f);
                            c = {s.r * part, s.g * part, s.b * part};
                        }
                        for (int k = 0; k < 3; ++k) to.at(x, y)[k] += c[k] / 4;
                    }
            if (cut) cut_off(to);
        }
        for (int i = kLevels - 1; i >= 0; --i) {
            if (i + 1 < kLevels) larger(l[i], l[i + 1], cut);
            Level across = blurred(l[i], false);
            if (cut) cut_off(across);
            Level both = blurred(across, true);
            if (cut) cut_off(both);
            if (i == 0 && keep && !cut) before = l[0].at(48, 20)[0], alone = both.at(48, 20)[0];
            if (keep && i + 1 < kLevels) larger(l[i], both, false);
            else l[i] = both;
        }
        return l[0];
    };
    Level whole = levels(false, true), less = levels(true, true), lost = levels(false, false), going_on = levels(false, true, true);
    CHECK(alone < 0.2f * before && whole.at(48, 20)[0] == before);
    const auto glow = [](Level& from, uint32_t x, uint32_t y, int k) { return 0.125f * from.read((x + 0.5f) / 2 - 0.5f, (y + 0.5f) / 2 - 0.5f, k); };
    CHECK(glow(less, 66, 48, 2) > 0.05f && glow(less, 92, 41, 0) > 0.02f);           // black places beside the sky and the lamp
    const auto shown = [&](Level& from) {
        return r.show(r.paint([&](uint32_t x, uint32_t y) {
            const Rgb s = scene(x, y);
            return Rgb{s.r + glow(from, x, y, 0), s.g + glow(from, x, y, 1), s.b + glow(from, x, y, 2)};
        }), &without);
    };
    const std::vector<uint8_t> a = r.show(r.paint(scene), &with), b = shown(whole), c = shown(less), dropped = shown(lost), on = shown(going_on), none = r.show(r.paint(scene), &without);
    REQUIRE(!a.empty() && !b.empty() && !c.empty() && !dropped.empty() && !on.empty() && !none.empty());
    int off = 0, off_dropped = 0, off_edge = 0, apart = 0;
    size_t where = 0;
    for (size_t i = 0; i < a.size(); ++i) {
        const int low = std::min(b[i], c[i]), high = std::max(b[i], c[i]), out = std::max(low - a[i], a[i] - high);
        if (out > off) off = out, where = i;
        apart = std::max(apart, high - low);
        off_dropped = std::max({off_dropped, low - dropped[i], dropped[i] - high});
        off_edge = std::max({off_edge, low - on[i], on[i] - high});
    }
    std::printf("      outside by %d (point %d, %d, colour %d: %d, between %d and %d); the limits are up to %d apart; edge %d\n", off, static_cast<int>(where / 4 % kAcross),
                static_cast<int>(where / 4 / kAcross), static_cast<int>(where % 4), a[where], c[where], b[where], apart, off_edge);
    CHECK(off <= 2);                                                                 // the levels read before they are joined: 6
    CHECK(off_dropped > 12);                                                         // so it would be seen if a level were not kept
    CHECK(off_edge > 6);                                                             // and if the light went on outside the picture
    CHECK(at(a, 92, 41)[0] > at(none, 92, 41)[0] + 10);
}

NXTEST(bloom_and_split) {
    Rig r;
    REQUIRE(r.make());
    const auto spot = [](uint32_t x0, float light) {
        return [=](uint32_t x, uint32_t y) { return x >= x0 && x < x0 + 8 && y >= 40 && y < 48 ? Rgb{light, light, light} : Rgb{0.05f, 0.05f, 0.05f}; };
    };
    own::Effects with = plain_exposure(), without = plain_exposure();
    with.bloom.strength = 0.125f;
    const Image bright = r.paint(spot(28, 60)), dim = r.paint(spot(28, 1.0f)), right = r.paint(spot(72, 60));
    const std::vector<uint8_t> a = r.show(bright, &with), b = r.show(bright, &without);
    REQUIRE(!a.empty() && !b.empty());
    CHECK(at(a, 32, 34)[0] > at(b, 32, 34)[0] + 20);                          // light around the spot
    CHECK(at(a, 32, 34)[0] > at(a, 32, 20)[0]);                               // that fades with the distance
    CHECK(near(at(a, 32, 34)[0], at(a, 32, 53)[0], 4) && near(at(a, 22, 44)[0], at(a, 41, 44)[0], 4));   // the same on each side
    CHECK(near(at(a, 126, 2)[0], at(b, 126, 2)[0], 2));
    CHECK(r.show(dim, &with) == r.show(dim, &without));                       // nothing above the threshold: no bloom at all

    // A colour without any red as BT.2020 has it stays one when it glows. Its red is below 0 in BT.709.
    const Image pure = r.paint(in_scene([](uint32_t, uint32_t) { return Rgb{-0.73f, 1.1125f, 2.1375f}; }));
    own::Effects glowing = with;
    glowing.bloom.strength = 10;
    const std::vector<uint8_t> p = r.show(pure, &without), q = r.show(pure, &glowing);
    REQUIRE(!p.empty() && !q.empty());
    CHECK(at(p, 64, 48)[0] < 4 && at(q, 64, 48)[0] < 4 && at(q, 64, 48)[1] > at(p, 64, 48)[1]);

    // The split view: the game's half is untouched, and what is outside our half has no effect on it (here a bright spot that a real frame
    // does not draw there).
    const std::vector<uint8_t> split = r.show(right, &with, {}, true), none = r.show(right, &without, {}, true);
    REQUIRE(!split.empty());
    CHECK(at(split, 64, 44)[0] == 0 && at(split, 64, 44)[1] == 255 && at(split, 127, 95)[1] == 255);
    CHECK(split == none);
    const std::vector<uint8_t> ours = r.show(bright, &with, {}, true);
    CHECK_EQ(at(ours, 20, 44)[0], at(a, 20, 44)[0]);
    CHECK_EQ(at(ours, 90, 44)[1], 255);
}

NXTEST(sizes_and_defaults) {
    Rig r;
    REQUIRE(r.make());
    const own::Effects e;                 // as it is when nothing could be read
    own::Output linear, hdr10;
    linear.encoding = Encoding::Linear;
    hdr10.encoding = Encoding::Pq;
    // New sizes, down to one that is too small for bloom, and other encodings, each while earlier frames are in flight.
    for (const VkExtent2D s : {VkExtent2D{kW, kH}, VkExtent2D{333, 201}, VkExtent2D{8, 6}, VkExtent2D{1, 1}, VkExtent2D{64, 256}}) {
        const Image scene = r.paint(flat(0.7f), s.width, s.height);
        for (const own::Output& out : {own::Output{}, linear, hdr10}) {
            const std::vector<uint8_t> px = r.show(scene, &e, out, s.width == kW, 2);
            REQUIRE(!px.empty());
            CHECK(at(px, 20, 20)[0] > 15 && at(px, 20, 20)[0] < 200);
        }
    }
    // The same with a new size and encoding in every frame and nothing that waits for the GPU between them.
    std::vector<Image> scenes;
    for (const VkExtent2D s : {VkExtent2D{kW, kH}, VkExtent2D{96, 200}, VkExtent2D{16, 9}, VkExtent2D{300, 64}}) scenes.push_back(r.paint(flat(0.7f), s.width, s.height));
    const own::Output outs[3] = {{}, linear, hdr10};
    for (int i = 0; i < 24; ++i) r.show(scenes[i % 4], &e, outs[i % 3], i % 5 == 0, 1, false);
    const std::vector<uint8_t> last = r.show(scenes[0], &e);
    REQUIRE(!last.empty());
    CHECK(at(last, 20, 20)[0] > 15 && at(last, 20, 20)[0] < 200);
}

// ---- Sharpening ----------------------------------------------------------------------------------------------------------------
// The formula of shaders/final_sharpen.frag once more, from the scene's light.
NXTEST(sharpening) {
    Rig r;
    REQUIRE(r.make());
    own::Effects e = plain_exposure();
    e.tone.toe = 1.0f;                        // dark light is shown as it is
    e.tone.peak = 4.0f;
    const Paint paint = [](uint32_t x, uint32_t y) {
        const float v = x == 30 && y == 48 ? 0.4f : x < 20 ? 0.1f : 0.2f;
        return Rgb{v, 0.5f * v, 0.3f};
    };
    const Image scene = r.paint(in_scene(paint, e.tone));
    using Encoding = own::Output::Encoding;
    for (const Encoding encoding : {Encoding::Srgb, Encoding::Linear, Encoding::Pq}) {
        own::Output out;
        out.encoding = encoding;
        // What the picture has to show for the scene's light: the curve changes nothing so far below white.
        const auto shown = [&](const Rgb& c) {
            const auto one = [&](float v) { return encoding == Encoding::Linear ? 255 * std::min(v / e.tone.white, 1.0f) : encoding == Encoding::Srgb ? srgb(v / e.tone.white) : pq(v * e.tone.nits); };
            if (encoding != Encoding::Pq) return std::array{one(c.r), one(c.g), one(c.b)};
            return std::array{one(0.6274039f * c.r + 0.3292830f * c.g + 0.0433131f * c.b), one(0.0690973f * c.r + 0.9195404f * c.g + 0.0113623f * c.b),
                              one(0.0163914f * c.r + 0.0880133f * c.g + 0.8955953f * c.b)};      // BT.2020
        };
        e.sharpness = 1.0f;
        r.enlarged = false;
        const auto plain = r.show(scene, &e, out);
        REQUIRE(!plain.empty());
        r.enlarged = true;
        e.sharpness = 0.0f;
        CHECK(r.show(scene, &e, out) == plain);
        for (const float s : {1.0f, 0.5f}) {
            e.sharpness = s;
            const auto px = r.show(scene, &e, out);
            REQUIRE(!px.empty());
            int wrong = 0, telling = 0;       // telling: where it would show if nothing was sharpened
            float worst = 0;
            for (int y = 40; y < 56; ++y)
                for (int x = 0; x < 40; ++x) {
                    const auto was = [&](int dx, int dy) { return paint(static_cast<uint32_t>(std::max(x + dx, 0)), static_cast<uint32_t>(y + dy)); };
                    const Rgb c = was(0, 0), left = was(-1, 0), right = was(1, 0), up = was(0, -1), down = was(0, 1);
                    const auto sharp = [&](float Rgb::*k) { return c.*k + s * (c.*k - (left.*k + right.*k + up.*k + down.*k) / 4) / 3; };
                    const Rgb to{sharp(&Rgb::r), sharp(&Rgb::g), sharp(&Rgb::b)};
                    const auto want = shown(to), before = shown(c);
                    for (int k = 0; k < 3; ++k) {
                        const float off = std::abs(static_cast<float>(at(px, static_cast<uint32_t>(x), static_cast<uint32_t>(y))[k]) - want[k]);
                        worst = std::max(worst, off);
                        wrong += off > 0.8f;          // half a step from the eight bits, the rest from the picture before
                        telling += std::abs(before[k] - want[k]) > 1.0f;
                    }
                    if (s == 1.0f && y == 48 && x == 30) CHECK(std::abs(to.r - 0.466667f) < 1e-5f);
                    if (s == 1.0f && y == 44 && x == 20) CHECK(std::abs(to.r - 0.208333f) < 1e-5f);
                }
            std::printf("      encoding %d, strength %.1f: off by %.2f steps at most, %d points tell\n", static_cast<int>(encoding), static_cast<double>(s),
                        static_cast<double>(worst), telling);
            CHECK_EQ(wrong, 0);
            CHECK(telling >= (encoding == Encoding::Srgb && s == 1.0f ? 2 * (2 * 15 + 1) : 2));   // both sides of the edge and the point, or the point, in two colours
        }
        // Beside the game's picture: that one stays as it is, and nothing of it gets into ours.
        const auto split = r.show(scene, &e, out, true);
        r.enlarged = false;
        const auto plain_split = r.show(scene, &e, out, true);
        REQUIRE(!split.empty() && !plain_split.empty());
        int differ = 0;
        for (uint32_t y = 0; y < kH; ++y)
            for (uint32_t x = kW / 2 - 4; x < kW; ++x) differ += std::memcmp(at(split, x, y), at(plain_split, x, y), 3) != 0;
        CHECK_EQ(differ, 0);
        CHECK(split != plain_split);
    }
}

// What the sharpening takes from a dark point beside a bright one brings it near black, where the picture between the two steps must be fine enough: it
// holds square roots in 10 bits, so a point c is off by up to sqrt(c) / 1023 there.
NXTEST(sharpening_beside_bright_things) {
    Rig r;
    REQUIRE(r.make());
    own::Effects e = plain_exposure();
    e.tone.toe = 1.0f;
    constexpr float kStrength = 1.0f, kBright = 0.4f;   // the strongest the game asks for
    // A stair: each dark point beside it has one or two bright neighbours.
    const Paint paint = [](uint32_t x, uint32_t y) {
        const float v = x / 2 > y / 2 % 8 + 20 ? kBright : 0.02f + 0.001f * static_cast<float>(y);
        return Rgb{v, v, v};
    };
    const Image scene = r.paint(in_scene(paint, e.tone));
    e.sharpness = kStrength;
    r.enlarged = true;
    const auto px = r.show(scene, &e, {});
    REQUIRE(!px.empty());
    int wrong = 0, dark = 0;                  // dark: made at least half as bright by it, and not black
    float worst = 0;
    for (int y = 1; y + 1 < static_cast<int>(kH); ++y)
        for (int x = 30; x < 64; ++x) {
            const auto was = [&](int dx, int dy) { return paint(static_cast<uint32_t>(x + dx), static_cast<uint32_t>(y + dy)).r / e.tone.white; };
            const float c = was(0, 0), around[4] = {was(-1, 0), was(1, 0), was(0, -1), was(0, 1)};
            float to = c * (1 + kStrength / 3), off = std::sqrt(c) / 1023 * (1 + kStrength / 3);
            for (const float n : around) {
                to -= n * kStrength / 12;
                off += std::sqrt(n) / 1023 * kStrength / 12;
            }
            const float want = srgb(std::max(to, 0.0f)), most = 0.8f + std::max(srgb(std::max(to + off, 0.0f)) - want, want - srgb(std::max(to - off, 0.0f)));   // 0.8 as above
            const float is = std::abs(static_cast<float>(at(px, static_cast<uint32_t>(x), static_cast<uint32_t>(y))[1]) - want);
            worst = std::max(worst, is);
            wrong += is > most;
            dark += c < kBright / 2 / e.tone.white && to > 0 && to < c / 2;
        }
    std::printf("      off by %.2f steps at most, %d points nearly black\n", static_cast<double>(worst), dark);
    CHECK_EQ(wrong, 0);
    CHECK(dark > 20);
}

// ---- The blurs of movement -----------------------------------------------------------------------------------------------------
NXTEST(motion_blur) {
    Rig r;
    REQUIRE(r.make());
    own::Blurs blurs;
    struct Off { Rig& r; own::Blurs& b; ~Off() { r.dev->wait_idle(); b.shutdown(); } } off{r, blurs};
    REQUIRE(blurs.init(r.shared));
    own::Effects e = plain_exposure();
    e.tone.toe = 1.0f;
    // A bright thing before a dark wall, and the sky above both.
    const auto thing = [](uint32_t x) { return x >= 40 && x < 88; };
    const Image scene = r.paint([&](uint32_t x, uint32_t y) { const float v = y < 16 ? 0.1f : thing(x) ? 0.8f : 0.02f; return Rgb{v, v, v}; });
    const Image depth = r.paint([&](uint32_t x, uint32_t y) { return Rgb{y < 16 ? 0.0f : thing(x) ? 0.5f : 0.1f, 0, 0}; });
    const auto show = [&](float way_x, float way_y, const own::Shutter& shutter, bool all = false) {
        const Image motion = r.paint([&](uint32_t x, uint32_t) { return all || thing(x) ? Rgb{way_x, way_y, 0} : Rgb{}; });
        e.shutter = shutter;
        std::vector<uint8_t> px;
        uint32_t w = 0, h = 0;
        own::FrameScene s;
        s.effects = std::shared_ptr<const own::Effects>(std::shared_ptr<void>(), &e);   // not owned
        FrameInfo fi;
        if (!r.rend->begin_frame(&fi)) return px;
        r.rend->capture_next_frame(&px, &w, &h);
        r.retired.collect(*r.dev, ++r.frame, own::kSlots);
        own::Context c;
        c.cb = fi.cmd;
        c.slot = fi.slot % own::kSlots;
        c.number = r.frame;
        c.scene = &s;
        c.extent = c.area.extent = {kW, kH};
        const VkImageView v = r.fin.record(c, r.shared, blurs.moving(c, &scene, depth.view, motion.view)->view, VK_NULL_HANDLE);
        r.pass.record(fi.cmd, fi.view, fi.extent, v ? v : r.game.view, c.extent, nullptr, false);
        r.rend->end_frame();
        return px;
    };
    const own::Shutter second{1.0f / 60, 8, 1.0f / 60};       // open all the time: a trail as long as the way
    const auto plain = show(-0.05f, 0, {});
    REQUIRE(!plain.empty());
    // How many columns changed from the thing's left edge on, and from its right one, and whether anything else did.
    struct Seen { int left = 0, right = 0, other = 0; };
    const auto seen = [&](const std::vector<uint8_t>& px) {
        Seen n;
        for (uint32_t x = 0; x < kW; ++x) {
            bool changed = false;
            for (uint32_t y = 0; y < kH; ++y) {
                const bool is = std::memcmp(at(px, x, y), at(plain, x, y), 3) != 0;
                if (y >= 16) changed |= is;
                else n.other += is;
            }
            if (!thing(x)) n.other += changed;
            else (x < 64 ? n.left : n.right) += changed;
        }
        return n;
    };
    const auto check = [&](const std::vector<uint8_t>& px, float left, float right) {
        REQUIRE(!px.empty());
        const Seen n = seen(px);
        std::printf("      changed %d columns on the left, %d on the right, %d elsewhere\n", n.left, n.right, n.other);
        CHECK(std::abs(static_cast<float>(n.left) - left) <= 1.5f);
        CHECK(std::abs(static_cast<float>(n.right) - right) <= 1.5f);
        CHECK_EQ(n.other, 0);
    };
    check(show(-0.05f, 0, second), 6.4f, 0);                   // it came from the left: only that side gets the wall mixed in
    check(show(0.05f, 0, second), 0, 6.4f);
    check(show(-0.05f, 0, second, true), 6.4f, 0);             // the wall and the sky move too: nothing nearer is mixed into them
    check(show(-0.05f, 0, {1.0f / 60, 8, 1.0f / 120}), 12.8f, 0);   // the same way in half the time
    check(show(-0.05f, 0, {1.0f / 120, 8, 1.0f / 60}), 3.2f, 0);
    check(show(-0.5f, 0, second), 0.1041f * kW, 0);            // no longer than that
    check(show(-0.00215f, 0, second), 0, 0);                   // too short, and just long enough without anything to see
    check(show(-0.0025f, 0, second), 0, 0);
    check(show(2, 2, second), 0, 0);                           // it was nowhere in the last picture
    check(show(-0.05f, 0, {1.0f / 60, 1, 1.0f / 60}), 0, 0);
    // Never darker than the wall nor brighter than the thing, and darkest at the edge.
    const auto px = show(-0.1f, 0, second);
    REQUIRE(!px.empty());
    float first = 0, last = 0;
    for (uint32_t y = 20; y < kH; ++y) {
        first += static_cast<float>(at(px, 40, y)[1]);
        last += static_cast<float>(at(px, 49, y)[1]);
        CHECK(at(px, 40, y)[1] >= at(plain, 20, y)[1] && at(px, 40, y)[1] < at(plain, 60, y)[1]);
    }
    CHECK(first < last);
}

// A long trail is smooth: all rows of the scene are alike, so what differs between them is the noise that shifts the points. And it is as strong as one of
// the game's 8 points, also where only a part of them lies behind.
NXTEST(motion_blur_without_dots) {
    Rig r;
    REQUIRE(r.make());
    own::Blurs blurs;
    struct Off { Rig& r; own::Blurs& b; ~Off() { r.dev->wait_idle(); b.shutdown(); } } off{r, blurs};
    REQUIRE(blurs.init(r.shared));
    own::Effects e = plain_exposure();
    e.tone = {.contrast = 1, .start = 0.18f, .length = 1, .toe = 1, .white = 1, .wide = false};   // a straight line
    const Image motion = r.paint([](uint32_t, uint32_t) { return Rgb{-0.2f, 0, 0}; });
    for (const bool half : {false, true}) {            // half: every other stripe of 16 is as far as the point, which does not count
        const auto lit = [](uint32_t x) { return x / 12 % 2 ? 0.7f : 0.1f; };
        const auto behind = [&](uint32_t x) { return !half || x / 16 % 2; };
        const auto far = [&](uint32_t x) { return behind(x) ? 0.1f + 0.002f * static_cast<float>(x) : 0.5f; };
        const Image scene = r.paint([&](uint32_t x, uint32_t) { return Rgb{lit(x), lit(x), lit(x)}; });
        const Image depth = r.paint([&](uint32_t x, uint32_t) { return Rgb{far(x), 0, 0}; });
        e.shutter = {1.0f / 60, 8, 1.0f / 60 / 6};     // 80 of the picture's 128 pixels
        std::vector<uint8_t> px;
        uint32_t w = 0, h = 0;
        own::FrameScene s;
        s.effects = std::shared_ptr<const own::Effects>(std::shared_ptr<void>(), &e);   // not owned
        FrameInfo fi;
        REQUIRE(r.rend->begin_frame(&fi));
        r.rend->capture_next_frame(&px, &w, &h);
        r.retired.collect(*r.dev, ++r.frame, own::kSlots);
        own::Context c;
        c.cb = fi.cmd;
        c.slot = fi.slot % own::kSlots;
        c.number = r.frame;
        c.scene = &s;
        c.extent = c.area.extent = {kW, kH};
        const VkImageView v = r.fin.record(c, r.shared, blurs.moving(c, &scene, depth.view, motion.view)->view, VK_NULL_HANDLE);
        r.pass.record(fi.cmd, fi.view, fi.extent, v ? v : r.game.view, c.extent, nullptr, false);
        r.rend->end_frame();
        REQUIRE(!px.empty());
        const auto light = [](uint8_t v) { const float f = static_cast<float>(v) / 255; return f <= 0.04045f ? f / 12.92f : std::pow((f + 0.055f) / 1.055f, 2.4f); };
        const float trail = 0.104111f * 6 * kW;
        float noise = 0, off = 0;
        int columns = 0;
        for (uint32_t x = 84; x < kW; ++x) {
            float mean = 0, square = 0;
            for (uint32_t y = 0; y < kH; ++y) { const float l = light(at(px, x, y)[1]); mean += l / kH; square += l * l / kH; }
            noise = std::max(noise, std::sqrt(std::max(square - mean * mean, 0.0f)));
            float sum = lit(x), n = 1;                 // the point itself and 7 more, wherever on their part of the way they are
            for (int i = 0; i < 700; ++i) {
                const auto q = static_cast<uint32_t>(static_cast<float>(x) + 0.5f - trail * (0.5f + (static_cast<float>(i) + 0.5f) / 100) / 7);
                if (far(q) < far(x)) sum += lit(q) / 100, n += 0.01f;
            }
            off = std::max(off, std::abs(mean - sum / n));
            ++columns;
        }
        std::printf("      %s: rows differ by %.3f, the trail by %.3f from the game's, over %d columns\n", half ? "half of it behind" : "all of it behind", noise, off, columns);
        CHECK(noise < 0.035f);
        CHECK(off < 0.02f);
    }
}

// The soft glow over people alone: by the rule on the CPU, only on people, less towards their top and bottom but not towards their sides, with light from
// beside them, by the exposed light, and with no mark left when it is off or nobody is known.
NXTEST(soft_glow_over_people) {
    Rig r;
    REQUIRE(r.make());
    own::Blurs blurs;
    struct Off { Rig& r; own::Blurs& b; ~Off() { r.dev->wait_idle(); b.shutdown(); } } off{r, blurs};
    REQUIRE(blurs.init(r.shared));
    own::Effects e = plain_exposure();
    const auto show = [&](const Paint& paint, float amount, float contrast, VkImageView people, float exposure = 1, VkBuffer measured = VK_NULL_HANDLE) {
        e.people_glow = {amount, contrast};
        std::vector<uint8_t> px;
        const Image scene = r.paint(paint, kW, kH, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
        uint32_t w = 0, h = 0;
        own::FrameScene s;
        s.effects = std::shared_ptr<const own::Effects>(std::shared_ptr<void>(), &e);   // not owned
        FrameInfo fi;
        if (!scene || !r.rend->begin_frame(&fi)) return px;
        r.rend->capture_next_frame(&px, &w, &h);
        r.retired.collect(*r.dev, ++r.frame, own::kSlots);
        own::Context c;
        c.cb = fi.cmd;
        c.slot = fi.slot % own::kSlots;
        c.number = r.frame;
        c.scene = &s;
        c.extent = c.area.extent = {kW, kH};
        c.surface_image = people;
        c.exposure = measured ? 0 : exposure;
        c.exposure_buffer = measured;
        blurs.people_glow(c, scene);
        const VkImageView v = r.fin.record(c, r.shared, scene.view, VK_NULL_HANDLE);
        r.pass.record(fi.cmd, fi.view, fi.extent, v ? v : r.game.view, c.extent, nullptr, false);
        r.rend->end_frame();
        return px;
    };
    const auto person = [](uint32_t x, uint32_t y) { return x >= 40 && x < 80 && y >= 20 && y < 70; };
    const Image mask = r.paint([&](uint32_t x, uint32_t y) { return Rgb{0.5f, 0.5f, 0.5f, person(x, y) ? 1.0f : 64 / 255.0f}; });
    const auto shown = [&](float light) { return srgb(curve(light, e.tone, e.tone.white) / e.tone.white); };
    const Paint even = flat(0.4f);
    const auto before = show(even, 0, 1, mask.view), one = show(even, 0.5f, 1, mask.view);
    REQUIRE(!before.empty() && !one.empty());
    CHECK(show(even, 0.5f, 1, VK_NULL_HANDLE) == before);
    int beside = 0;
    for (uint32_t y = 0; y < kH; ++y)
        for (uint32_t x = 0; x < kW; ++x) beside += !person(x, y) && at(one, x, y)[1] != at(before, x, y)[1];
    CHECK_EQ(beside, 0);
    CHECK(near(at(one, 60, 45)[0], shown(0.4f + 0.5f * 0.36464f), 2));
    CHECK(near(at(one, 41, 45)[0], at(one, 60, 45)[0]) && near(at(one, 78, 45)[0], at(one, 60, 45)[0]));   // across it reads what is beside people too
    // Down it reads only people: at the first row the middle of the bell and one side, and a quarter of that row is the empty one above it.
    CHECK(near(at(one, 60, 20)[0], shown(0.4f + 0.5f * 0.36464f * 0.60118f * 0.75f), 3) && near(at(one, 60, 69)[0], at(one, 60, 20)[0], 1));
    CHECK(near(at(show(even, 0.5f, 2, mask.view), 60, 45)[0], shown(0.4f + 0.5f * 0.47079f), 2));
    // A quarter of the exposure, known or measured, and four times the light: the same picture.
    e.exposure.fixed = 0.25f;
    const float quarter[4] = {0.25f, 0, 0, 0};
    Buffer measured;
    REQUIRE(r.dev->create_buffer(sizeof quarter, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, MemoryUse::Upload, &measured, "own test exposure") == VK_SUCCESS);
    std::memcpy(measured.mapped, quarter, sizeof quarter);
    r.dev->flush_buffer(measured);
    const auto known = show(flat(1.6f), 0.5f, 1, mask.view, 0.25f), found = show(flat(1.6f), 0.5f, 1, mask.view, 0, measured.buffer);
    CHECK(near(at(known, 60, 45)[0], at(one, 60, 45)[0]) && known == found);
    r.dev->wait_idle();
    r.dev->destroy_buffer(measured);
    e.exposure.fixed = 1;
    // A bright wall beside a dark person shines into them, and a point without a number stays one point.
    const auto wall = show([&](uint32_t x, uint32_t) { return x < 40 ? Rgb{1, 1, 1} : Rgb{0, 0, 0}; }, 1, 1, mask.view);
    CHECK(at(wall, 41, 45)[0] > 20 && at(wall, 41, 45)[0] > at(wall, 44, 45)[0] && at(wall, 60, 45)[0] == 0);
    const auto bad = show([&](uint32_t x, uint32_t y) { const float v = x == 60 && y == 45 ? NAN : 0.4f; return Rgb{v, v, v}; }, 0.5f, 1, mask.view);
    REQUIRE(!bad.empty());
    CHECK(near(at(bad, 66, 45)[0], at(one, 66, 45)[0], 12) && near(at(bad, 75, 60)[0], at(one, 75, 60)[0]));
}

// Time turned back: against the same rule on the CPU at the end of each wave, which people it makes out, and that it counts in the light as shown.
NXTEST(time_turned_back) {
    Rig r;
    REQUIRE(r.make());
    own::Blurs blurs;
    struct Off { Rig& r; own::Blurs& b; ~Off() { r.dev->wait_idle(); b.shutdown(); } } off{r, blurs};
    REQUIRE(blurs.init(r.shared));
    own::Effects e = plain_exposure();
    e.tone.wide = false;                      // the colours are reckoned in BT.709 here
    const float white = e.tone.white;
    bool late = false;                        // the picture is that of the late effects
    const auto show = [&](const Image& scene, float progress, VkImageView people, float exposure = 1, VkBuffer measured = VK_NULL_HANDLE) {
        e.time_back.progress = progress;
        e.time_back.dark = {0.4f, 0.1f, 0.2f};
        e.time_back.bright = {0.2f, 0.1f, 0.5f};
        e.time_back.tint = {0.8f, 0.5f, 1.0f};
        std::vector<uint8_t> px;
        uint32_t w = 0, h = 0;
        own::FrameScene s;
        s.effects = std::shared_ptr<const own::Effects>(std::shared_ptr<void>(), &e);   // not owned
        FrameInfo fi;
        if (!r.rend->begin_frame(&fi)) return px;
        r.rend->capture_next_frame(&px, &w, &h);
        r.retired.collect(*r.dev, ++r.frame, own::kSlots);
        own::Context c;
        c.cb = fi.cmd;
        c.slot = fi.slot % own::kSlots;
        c.number = r.frame;
        c.scene = &s;
        c.extent = c.area.extent = {kW, kH};
        c.surface_image = people;
        c.exposure = exposure;
        c.exposure_buffer = measured;
        const VkImageView v = r.fin.record(c, r.shared, (late ? blurs.time_back_late(c, &scene, VK_NULL_HANDLE) : blurs.time_back(c, &scene))->view, VK_NULL_HANDLE);
        r.pass.record(fi.cmd, fi.view, fi.extent, v ? v : r.game.view, c.extent, nullptr, false);
        r.rend->end_frame();
        return px;
    };
    const auto most = [](const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
        int d = a.size() == b.size() && !a.empty() ? 0 : 255;
        for (size_t i = 0; i < std::min(a.size(), b.size()); ++i) d = std::max(d, std::abs(a[i] - b[i]));
        return d;
    };
    const auto person = [](uint32_t x, uint32_t y) { return x >= 40 && x < 70 && y >= 20 && y < 80; };
    const Paint paint = [](uint32_t x, uint32_t y) { return Rgb{0.02f + 0.008f * static_cast<float>(x), 0.3f, 0.01f * static_cast<float>(y)}; };
    const auto mark = [](uint32_t x, uint32_t y) { return x >= 90 && x < 110 && y >= 20 && y < 80; };
    const Image scene = r.paint(paint), mask = r.paint([&](uint32_t x, uint32_t y) {
        if (x >= 115) return Rgb{0, 0, 0.5f, 64 / 255.0f};      // a surface that has a mark's alpha
        return Rgb{0, 0, 0, person(x, y) ? 1.0f : mark(x, y) ? 64 / 255.0f : 0.4f};
    });
    const auto luma = [](const Rgb& c) { return 0.299f * c.r + 0.587f * c.g + 0.114f * c.b; };
    // What the scene has to look like when a wave is through. light: how much brighter the scene is than what is shown.
    const auto expected = [&](bool second, bool people, float light) {
        return r.paint([&, second, people, light](uint32_t x, uint32_t y) {
            Rgb c = paint(x, y);
            c = {c.r * light / white, c.g * light / white, c.b * light / white};
            const float l = std::min(luma(c), 1.0f);
            const Rgb wash = {(0.4f - 0.2f * l) / white, 0.1f / white, (0.2f + 0.3f * l) / white};   // it is given in light, not in shares of white
            const auto out = [&](Rgb v) { return Rgb{v.r * white / light, v.g * white / light, v.b * white / light}; };
            if (people && person(x, y)) return second ? out(c) : out({std::max(1 - c.r, 0.0f), std::max(1 - c.g, 0.0f), std::max(1 - c.b, 0.0f)});
            if (!second) return out(wash);
            if (people && mark(x, y)) return out(c);
            const float far = std::hypot((static_cast<float>(x) + 0.5f - kW / 2.0f) / kH, (static_cast<float>(y) + 0.5f - kH / 2.0f) / kH);
            const float t = std::clamp((far - 0.3f) / 0.5f, 0.0f, 1.0f), share = 0.05f * t * t * (3 - 2 * t), grey = luma(c);
            const auto mix = [&](float a, float b) { return a + (b - a) * share; };
            return out({mix(0.8f * grey, wash.r), mix(0.5f * grey, wash.g), mix(grey, wash.b)});
        });
    };
    const auto plain = show(scene, 0, mask.view);
    REQUIRE(!plain.empty());
    constexpr float kFirst = 1 / 1.8f;     // the first wave is through
    for (const bool people : {true, false}) {
        const VkImageView who = people ? mask.view : VK_NULL_HANDLE;
        CHECK(most(show(scene, kFirst, who), show(expected(false, people, 1), 0, who)) <= 1);
        CHECK(most(show(scene, 1, who), show(expected(true, people, 1), 0, who)) <= 1);
    }
    // On the way the middle is done first, and the second wave leaves the corners to the first one.
    const auto early = show(scene, 0.2f * kFirst, mask.view), washed = show(scene, kFirst, mask.view), halfway = show(scene, kFirst + 0.4f * (1 - kFirst), mask.view),
               done = show(scene, 1, mask.view);
    CHECK(std::memcmp(at(early, 0, 0), at(plain, 0, 0), 3) == 0);
    CHECK(std::memcmp(at(early, 80, 48), at(plain, 80, 48), 3) != 0);
    CHECK(std::memcmp(at(halfway, 0, 0), at(washed, 0, 0), 3) == 0);
    CHECK(std::memcmp(at(halfway, 72, 48), at(done, 72, 48), 3) == 0);
    // Three times as much light on the display: a known exposure, and one that is measured.
    Buffer three;
    REQUIRE(r.dev->create_buffer(16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, MemoryUse::Upload, &three, "own test exposure") == VK_SUCCESS);
    *static_cast<float*>(three.mapped) = 3;
    r.dev->flush_buffer(three);
    const auto known = show(scene, kFirst, mask.view, 3), measured = show(scene, kFirst, mask.view, 0, three.buffer);
    CHECK(most(known, show(expected(false, true, 3), 0, mask.view)) <= 1);
    CHECK(known == measured && known != washed);
    r.dev->wait_idle();
    r.dev->destroy_buffer(three);
    // The late effects' picture gets no more of the dark colour than it covers: laid over a washed world it is as if both had been washed together.
    late = true;
    const auto stays = [](uint32_t x, uint32_t) { return x < 40 ? 1.0f : x < 100 ? 0.4f : 0.0f; };
    const Paint sparks = [&](uint32_t x, uint32_t y) { Rgb c = y < 20 ? Rgb{0, 0, 0} : paint(x, y); c.a = stays(x, y); return c; };
    const Image over = r.paint(sparks), washed_over = r.paint([&](uint32_t x, uint32_t y) {
        const Rgb c = sparks(x, y);
        const float l = std::min(luma({c.r / white, c.g / white, c.b / white}), 1.0f), k = 1 - c.a;
        return Rgb{0.4f * k - 0.2f * l, 0.1f * k, 0.2f * k + 0.3f * l, 1};
    });
    late = false;
    const auto right = show(washed_over, 0, VK_NULL_HANDLE);
    late = true;
    CHECK(most(show(over, kFirst, mask.view), right) <= 1);   // the people of the scene say nothing about it
    // Some of them take light away: below 0 there, and it still counts for the half that is not washed.
    const Image takes = r.paint([&](uint32_t, uint32_t) { return Rgb{-0.1f * white, -0.1f * white, -0.1f * white, 0}; }),
                half_washed = r.paint([&](uint32_t, uint32_t) { return Rgb{0.2f - 0.05f * white, 0.05f - 0.05f * white, 0.1f - 0.05f * white, 1}; });
    late = false;
    const auto darker = show(half_washed, 0, VK_NULL_HANDLE);
    late = true;
    e.time_back.wash = 0.5f;
    CHECK(most(show(takes, kFirst, VK_NULL_HANDLE), darker) <= 1);
    // It never draws on the scene that it is laid over next.
    FrameInfo fi;
    REQUIRE(r.rend->begin_frame(&fi));
    r.retired.collect(*r.dev, ++r.frame, own::kSlots);
    own::FrameScene s;
    s.effects = std::shared_ptr<const own::Effects>(std::shared_ptr<void>(), &e);
    own::Context c;
    c.cb = fi.cmd;
    c.slot = fi.slot % own::kSlots;
    c.number = r.frame;
    c.scene = &s;
    c.extent = c.area.extent = {kW, kH};
    c.exposure = 1;
    const Image* before = blurs.time_back(c, &scene);
    const Image* after = blurs.time_back_late(c, &over, before->view);
    CHECK(before != &scene && after != &over && after != before);
    r.pass.record(fi.cmd, fi.view, fi.extent, after->view, c.extent, nullptr, false);
    r.rend->end_frame();
}

NXTEST(streaks) {
    Rig r;
    REQUIRE(r.make());
    own::Blurs blurs;
    struct Off { Rig& r; own::Blurs& b; ~Off() { r.dev->wait_idle(); b.shutdown(); } } off{r, blurs};
    REQUIRE(blurs.init(r.shared));
    own::Effects e = plain_exposure();
    e.tone.toe = 1.0f;
    const float dark = 0.02f, bright = 0.6f;
    const auto show = [&](const Image& scene, const own::Streaks& streaks, bool top_first = false, uint32_t split = 1) {
        e.streaks = streaks;
        std::vector<uint8_t> px;
        uint32_t w = 0, h = 0;
        own::FrameScene s;
        s.effects = std::shared_ptr<const own::Effects>(std::shared_ptr<void>(), &e);   // not owned
        FrameInfo fi;
        if (!r.rend->begin_frame(&fi)) return px;
        r.rend->capture_next_frame(&px, &w, &h);
        r.retired.collect(*r.dev, ++r.frame, own::kSlots);
        own::Context c;
        c.cb = fi.cmd;
        c.slot = fi.slot % own::kSlots;
        c.number = r.frame;
        c.scene = &s;
        c.extent = {scene.extent.width, scene.extent.height};
        c.area.extent = {c.extent.width / split, c.extent.height};
        c.viewport.height = top_first ? -1.0f : 1.0f;
        const VkImageView v = r.fin.record(c, r.shared, blurs.streaks(c, scene.view), split > 1 ? r.game.view : VK_NULL_HANDLE);
        r.pass.record(fi.cmd, fi.view, fi.extent, v ? v : r.game.view, c.extent, nullptr, false);
        r.rend->end_frame();
        return px;
    };
    const auto stripe = [&](uint32_t x, uint32_t) { const float v = x < 16 ? bright : dark; return Rgb{v, v, v}; };
    const Image scene = r.paint(stripe);
    const auto plain = show(scene, {});
    REQUIRE(!plain.empty());
    CHECK(show(scene, {10, 1}) == plain);
    // Every point left of the middle gets the mean of the way to the right of it, here ten points over 0.39 of the way to the middle.
    for (const uint32_t split : {1u, 2u}) {
        const auto px = show(scene, {10, 10}, false, split);
        REQUIRE(!px.empty());
        int wrong = 0;
        for (uint32_t x = 0; x < kW / split; ++x) {
            const float way = (64 - (static_cast<float>(x) + 0.5f)) * 10 * 100 / 2560 * 0.9f, left = 16 - (static_cast<float>(x) + 0.5f);
            const float share = left <= 0 ? 0 : way <= left ? 1 : left / way;
            const float is = (linear(at(px, x, 48)[1]) - linear(at(plain, 100, 48)[1])) / (linear(at(plain, 2, 48)[1]) - linear(at(plain, 100, 48)[1]));
            wrong += std::abs(is - share) > 0.11f;           // the steps of the points
        }
        CHECK_EQ(wrong, 0);
        CHECK(std::memcmp(at(px, 63, 48), at(plain, 63, 48), 3) == 0);
        CHECK(split == 1 || std::memcmp(at(px, 100, 48), at(plain, 100, 48), 3) != 0);   // the game's picture there
    }
    // The zoom of the world map goes on beyond the point: what lies a little behind it gets in too.
    const Image behind = r.paint([&](uint32_t x, uint32_t) { const float v = x >= 68 && x < 76 ? bright : dark; return Rgb{v, v, v}; });
    const auto before = show(behind, {}), zoomed = show(behind, {40, 64});
    REQUIRE(!before.empty() && !zoomed.empty());
    CHECK(at(zoomed, 40, 48)[1] > at(before, 40, 48)[1] + 10);
    CHECK(std::memcmp(at(show(behind, {20, 64}), 40, 48), at(before, 40, 48), 3) == 0);
    // The same share of a picture twice the size.
    const Image twice = r.paint([&](uint32_t x, uint32_t y) { return stripe(x / 2, y / 2); }, kW * 2, kH * 2);
    const auto small = show(scene, {10, 10}), large = show(twice, {10, 10});
    REQUIRE(small.size() == large.size());
    float apart = 0;
    for (uint32_t x = 0; x < kW; ++x) apart = std::max(apart, std::abs(linear(at(small, x, 48)[1]) - linear(at(large, x, 48)[1])) / (bright - dark));
    std::printf("      twice the size: off by %.3f\n", apart);
    CHECK(apart <= 0.12f);
    // The point is counted from the top, whichever row is the picture's first.
    const Image low = r.paint([&](uint32_t, uint32_t y) { const float v = y >= 40 && y < 56 ? bright : dark; return Rgb{v, v, v}; });
    const auto still = show(low, {});
    for (const bool top_first : {false, true}) {
        const auto px = show(low, {10, 16, {0.5f, 0.0f}}, top_first);     // towards the top
        REQUIRE(!px.empty() && !still.empty());
        const uint32_t behind = top_first ? 65 : 30, before = top_first ? 35 : 60;   // the top is the first row, or the last
        CHECK(at(px, 64, behind)[1] > at(still, 64, behind)[1] + 10);
        CHECK(std::memcmp(at(px, 64, before), at(still, 64, before), 3) == 0);
    }
}

// The game's 13 points once more, twice across and twice down, against the one bell that is drawn for them.
NXTEST(soft_picture) {
    Rig r;
    REQUIRE(r.make());
    own::Blurs blurs;
    struct Off { Rig& r; own::Blurs& b; ~Off() { r.dev->wait_idle(); b.shutdown(); } } off{r, blurs};
    REQUIRE(blurs.init(r.shared));
    own::Effects e = plain_exposure();
    e.tone.toe = 1.0f;
    const auto stripes = [](uint32_t x, uint32_t y) { const float v = (x >= 40 && x < 60) || (y >= 30 && y < 40 && x > 80) ? 0.6f : 0.02f; return Rgb{v, v, v}; };
    const Image scene = r.paint(stripes);
    bool did = false;
    const auto show = [&](const own::Soften& soften, uint32_t split = 1) {
        e.soften = soften;
        std::vector<uint8_t> px;
        uint32_t w = 0, h = 0;
        own::FrameScene s;
        s.effects = std::shared_ptr<const own::Effects>(std::shared_ptr<void>(), &e);   // not owned
        FrameInfo fi;
        if (!r.rend->begin_frame(&fi)) return px;
        r.rend->capture_next_frame(&px, &w, &h);
        r.retired.collect(*r.dev, ++r.frame, own::kSlots);
        own::Context c;
        c.cb = fi.cmd;
        c.slot = fi.slot % own::kSlots;
        c.number = r.frame;
        c.scene = &s;
        c.extent = {kW, kH};
        c.area.extent = {kW / split, kH};
        const VkImageView soft = blurs.soften(c, scene.view);
        did = soft != scene.view;
        const VkImageView v = r.fin.record(c, r.shared, soft, split > 1 ? r.game.view : VK_NULL_HANDLE);
        r.pass.record(fi.cmd, fi.view, fi.extent, v ? v : r.game.view, c.extent, nullptr, false);
        r.rend->end_frame();
        return px;
    };
    const auto plain = show({});
    REQUIRE(!plain.empty() && !did);
    CHECK(show({0.5f, 2}) == plain && !did);      // half a step of a 1440th: nothing to see on 96 lines
    // A step of one pixel here.
    const float one = 1440.0f / kH;
    std::vector<float> want(size_t{kW} * kH), next(want.size());
    for (uint32_t y = 0; y < kH; ++y)
        for (uint32_t x = 0; x < kW; ++x) want[y * kW + x] = stripes(x, y).r;
    constexpr float kWeights[4] = {0.19648255f, 0.29690698f, 0.09447040f, 0.01038136f}, kPlaces[4] = {0, 1.41176474f, 3.29411769f, 5.17647076f};
    for (int turn = 0; turn < 2; ++turn)
        for (const bool down : {false, true}) {
            const auto read = [&](int x, int y, float by) {
                const int whole = static_cast<int>(std::floor(by));
                const auto px = [&](int k) {
                    return want[static_cast<size_t>(std::clamp(y + (down ? k : 0), 0, static_cast<int>(kH) - 1)) * kW + static_cast<size_t>(std::clamp(x + (down ? 0 : k), 0, static_cast<int>(kW) - 1))];
                };
                return px(whole) + (px(whole + 1) - px(whole)) * (by - static_cast<float>(whole));
            };
            for (int y = 0; y < static_cast<int>(kH); ++y)
                for (int x = 0; x < static_cast<int>(kW); ++x) {
                    float sum = kWeights[0] * read(x, y, 0);
                    for (int i = 1; i < 4; ++i) sum += kWeights[i] * (read(x, y, kPlaces[i]) + read(x, y, -kPlaces[i]));
                    next[static_cast<size_t>(y) * kW + static_cast<size_t>(x)] = sum;
                }
            std::swap(want, next);
        }
    const auto soft = show({one, 2});
    REQUIRE(!soft.empty() && did);
    float apart = 0;
    for (uint32_t y = 0; y < kH; ++y)
        for (uint32_t x = 0; x < kW; ++x) apart = std::max(apart, std::abs(linear(at(soft, x, y)[1]) - want[y * kW + x] / e.tone.white));
    std::printf("      off by %.4f of white\n", apart);
    CHECK(apart < 0.012f);
    e.glow_as_drawn = true;                                // [gfx] own_glow_width = picture: its step is in points of this picture
    CHECK(show({1, 2}) == soft);
    e.glow_as_drawn = false;
    // Beside the game's picture nothing of that gets in.
    const auto split = show({one, 2}, 2);
    REQUIRE(!split.empty());
    CHECK(std::abs(at(split, 63, 80)[1] - at(soft, 63, 80)[1]) <= 12 && std::memcmp(at(split, 100, 80), at(soft, 100, 80), 3) != 0);
    CHECK_EQ(at(split, 63, 80)[0], at(split, 63, 80)[1]);
}

// One point that is endless, too bright for 16 bits or no number does not make holes in what is around it, and neither does the white that a very
// low exposure asks for.
NXTEST(bad_points) {
    Rig r;
    REQUIRE(r.make());
    own::Blurs blurs;
    struct Off { Rig& r; own::Blurs& b; ~Off() { r.dev->wait_idle(); b.shutdown(); } } off{r, blurs};
    REQUIRE(blurs.init(r.shared));
    enum Kind { Moving, Back, Streaks, Soft, BackAndSoft, None };
    constexpr uint32_t kX = 38, kY = 48;      // just beyond the near side's edge, where its trails come from
    const Image depth = r.paint([](uint32_t x, uint32_t) { return Rgb{x < 40 ? 0.1f : 0.5f, 0, 0}; }), motion = r.paint([](uint32_t, uint32_t) { return Rgb{-0.05f, 0, 0}; });
    const Image people = r.paint([](uint32_t, uint32_t) { return Rgb{0, 0, 0, 1}; });
    const auto show = [&](Kind kind, const Image& scene, float exposure = 1, bool wide = false) {
        own::Effects e = plain_exposure();
        e.tone.toe = 1.0f;
        e.tone.wide = wide;
        own::Output out;
        if (wide) out.encoding = own::Output::Encoding::Pq;
        e.exposure.fixed = exposure;
        e.shutter.open = kind == Moving ? 1.0f / 60 : 0;
        e.streaks = {kind == Streaks ? 10.0f : 0, 10};
        e.soften.radius = kind == Soft || kind == BackAndSoft ? 1440.0f / kH : 0;
        e.time_back.progress = kind == Back || kind == BackAndSoft ? 1 / 1.8f : 0;   // the first wave is through
        e.time_back.dark = e.time_back.bright = {0.3f, 0.3f, 0.3f};
        std::vector<uint8_t> px;
        uint32_t w = 0, h = 0;
        own::FrameScene s;
        s.effects = std::shared_ptr<const own::Effects>(std::shared_ptr<void>(), &e);   // not owned
        FrameInfo fi;
        if (!r.rend->begin_frame(&fi)) return px;
        r.rend->capture_next_frame(&px, &w, &h);
        r.retired.collect(*r.dev, ++r.frame, own::kSlots);
        own::Context c;
        c.cb = fi.cmd;
        c.slot = fi.slot % own::kSlots;
        c.number = r.frame;
        c.scene = &s;
        c.extent = c.area.extent = {kW, kH};
        c.exposure = exposure;
        c.surface_image = kind == BackAndSoft ? people.view : VK_NULL_HANDLE;
        const Image* first = blurs.time_back(c, blurs.moving(c, &scene, depth.view, motion.view));
        const VkImageView v = r.fin.record(c, r.shared, blurs.soften(c, blurs.streaks(c, first->view)), VK_NULL_HANDLE, out);
        r.pass.record(fi.cmd, fi.view, fi.extent, v ? v : r.game.view, c.extent, nullptr, false);
        r.rend->end_frame();
        return px;
    };
    const auto all = [&](float v) { return r.paint([v](uint32_t, uint32_t) { return Rgb{v, v, v}; }); };
    const Image good = all(0.3f);
    for (const float value : {NAN, INFINITY, -INFINITY, 1e9f}) {
        const Image bad = r.paint([value](uint32_t x, uint32_t y) { const float v = x == kX && y == kY ? value : 0.3f; return Rgb{v, v, v}; });
        for (const Kind kind : {Moving, Back, Streaks, Soft}) {
            const auto is = show(kind, bad), was = show(kind, good);
            REQUIRE(!is.empty() && is.size() == was.size());
            int holes = 0, changed = 0;
            for (uint32_t y = 0; y < kH; ++y)
                for (uint32_t x = 0; x < kW; ++x) {
                    if (x == kX && y == kY) continue;
                    holes += linear(at(is, x, y)[1]) < 0.6f * linear(at(was, x, y)[1]);
                    changed += std::abs(at(is, x, y)[1] - at(was, x, y)[1]) > 1;
                }
            if (holes) std::printf("      effect %d, a point of %g: %d holes\n", kind, static_cast<double>(value), holes);
            CHECK_EQ(holes, 0);
            CHECK(changed <= 21 * 21 - 1);         // the soft picture's bell reaches three deviations of 2.8 pixels, in pairs: 10 to each side
        }
    }
    // The negative of black is the display's white. An exposure of a hundred thousandth would need more light for it than 16 bits hold.
    const Image black = all(0), most = all(65000);
    const auto negative = show(BackAndSoft, black, 1e-5f), brightest = show(Soft, most, 1e-5f);
    REQUIRE(!negative.empty() && negative.size() == brightest.size());
    int off_by = 0;
    for (size_t i = 0; i < negative.size(); ++i) off_by = std::max(off_by, std::abs(negative[i] - brightest[i]));
    CHECK(off_by <= 1);
    CHECK(at(negative, 64, 48)[1] > 60 && at(negative, 64, 48)[1] < 250);
    // A red below 0 is no bad point: it is a blue that BT.709 does not have, and in an HDR10 picture it stays that.
    own::ToneCurve hdr = plain_exposure().tone;
    hdr.wide = true;
    const Image blue = r.paint(in_scene([](uint32_t, uint32_t) { return Rgb{-0.1f, 0.3f, 0.5f}; }, hdr)), cut = r.paint(in_scene([](uint32_t, uint32_t) { return Rgb{0, 0.3f, 0.5f}; }, hdr));
    const auto apart = [](const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
        int most = a.empty() || a.size() != b.size() ? 255 : 0;
        for (size_t i = 0; i < std::min(a.size(), b.size()); ++i) most = std::max(most, std::abs(a[i] - b[i]));
        return most;
    };
    const auto as_it_is = show(None, blue, 1, true);
    CHECK(apart(as_it_is, show(None, cut, 1, true)) > 3);
    for (const Kind kind : {Moving, Streaks, Soft}) CHECK(apart(as_it_is, show(kind, blue, 1, true)) <= 1);
}

// ---- The focus blur ------------------------------------------------------------------------------------------------------------
namespace {
// Shows a picture through a lens. The camera is the one of World below: a point z metres away has the depth 0.1 / z.
struct Lensed {
    Rig& r;
    own::Focus focus;
    own::Effects e = plain_exposure();
    float exposure = 1;                       // that the steps are told of. The picture is always shown with 1
    bool ok, did = false;                     // did: the last picture went through it
    own::Output out;
    explicit Lensed(Rig& rig) : r(rig), ok(focus.init(rig.shared)) { e.tone.toe = 1.0f; }   // dark light is shown as it is
    ~Lensed() {
        r.dev->wait_idle();
        focus.shutdown();
    }
    std::vector<uint8_t> show(const Image& picture, const Image& depth, const own::Lens& lens, uint32_t split = 1, VkImageView motion = VK_NULL_HANDLE, int frames = 1, std::array<float, 2> shake = {}) {
        std::vector<uint8_t> px;
        uint32_t w = 0, h = 0;
        e.lens = lens;
        own::FrameScene s;
        s.effects = std::shared_ptr<const own::Effects>(std::shared_ptr<void>(), &e);   // not owned
        own::FrameUniforms u{};
        const float m[16] = {1, 0, 0, 0, 0, 1, 0, -2, 0, 0, 0, 0.1f, 0, 0, -1, 0};
        std::copy_n(m, 16, u.clip);
        u.eye[1] = 2;
        for (int i = 0; i < frames; ++i) {
            FrameInfo fi;
            if (!r.rend->begin_frame(&fi)) return {};
            if (i == frames - 1) r.rend->capture_next_frame(&px, &w, &h);
            r.retired.collect(*r.dev, ++r.frame, own::kSlots);
            own::Context c;
            c.cb = fi.cmd;
            c.slot = fi.slot % own::kSlots;
            c.number = r.frame;
            c.scene = &s;
            c.uniforms = &u;
            c.extent = {picture.extent.width, picture.extent.height};
            c.area.extent = {c.extent.width / split, c.extent.height};
            c.exposure = exposure;
            const VkImageView soft = focus.record(c, picture.view, depth.view, {depth.extent.width, depth.extent.height}, motion, true, {shake[0], shake[1]});
            did = soft != picture.view;
            const VkImageView v = r.fin.record(c, r.shared, soft, split > 1 ? r.game.view : VK_NULL_HANDLE, out);
            r.pass.record(fi.cmd, fi.view, fi.extent, v ? v : r.game.view, c.extent, nullptr, false);
            r.rend->end_frame();
            if (!v) return {};
        }
        return px;
    }
};
}  // namespace

NXTEST(focus) {
    Rig r;
    REQUIRE(r.make());
    Lensed l(r);
    REQUIRE(l.ok);
    const Paint halves = [](uint32_t x, uint32_t) { const float v = x < 64 ? 0.02f : 0.15f; return Rgb{v, v, v}; };
    const auto away = [&](float z) { return r.paint([z](uint32_t, uint32_t) { return Rgb{0.1f / z, 0, 0}; }); };
    const Image scene = r.paint(halves), at_1 = away(1), at_5 = away(5), at_6 = away(6), at_500 = away(500);
    const std::vector<uint8_t> sharp = l.show(scene, at_500, {0, 5});
    REQUIRE(!sharp.empty());
    CHECK(!l.did);
    CHECK(l.show(scene, at_500, {0.02f, 5}) == sharp && !l.did);   // too little to see
    // At the focus, and nearer than it.
    for (const auto& [depth, front] : {std::pair{at_5, true}, {at_1, false}}) {
        CHECK(l.show(scene, depth, {1, 5, front}) == sharp);
        CHECK(l.did);
    }
    // Far away: the edge gets as wide as the lens says, the light stays the same in all, and further away from the edge nothing changes.
    const auto width = [&](const std::vector<uint8_t>& px) {   // how far the light got, in pixels: the edge's mean distance
        float moved = 0, sum = 0, before = 0;
        for (uint32_t x = 0; x < kW; ++x) {
            const float is = linear(at(px, x, 48)[1]), was = linear(at(sharp, x, 48)[1]);
            moved += std::abs(is - was) / (linear(at(sharp, 100, 48)[1]) - linear(at(sharp, 20, 48)[1]));
            sum += is;
            before += was;
            if (x < 57 || x > 70) CHECK(near(at(px, x, 48)[1], at(sharp, x, 48)[1]));
            if (x) CHECK(at(px, x, 48)[1] >= at(px, x - 1, 48)[1]);
        }
        CHECK(std::abs(sum / before - 1) < 0.01f);
        return moved;
    };
    const float wide = width(l.show(scene, at_500, {1, 5})), narrow = width(l.show(scene, at_500, {0.09f, 5})), closer = width(l.show(scene, at_6, {1, 5})),
                before = width(l.show(scene, at_1, {1, 5, true}));
    std::printf("      the edge: far away %.2f, a small blur %.2f, just behind the focus %.2f, before it %.2f\n", wide, narrow, closer, before);
    CHECK(wide > 1.0f && wide < 3.0f);
    CHECK(closer > 0.1f && closer < wide * 0.8f && narrow > 0.1f && narrow <= closer);
    CHECK(std::abs(before - wide) < 0.2f);
    // Something sharp before what is soft keeps its picture up to its edge.
    const Image both = r.paint([](uint32_t x, uint32_t) { return Rgb{x < 64 ? 0.02f : 0.0002f, 0, 0}; });
    const std::vector<uint8_t> person = l.show(scene, both, {1, 5});
    for (uint32_t x = 0; x < 62; ++x) CHECK_EQ(at(person, x, 48)[1], at(sharp, x, 48)[1]);
    // The scene is moved by four pixels and the picture is not: the softness follows the picture.
    const Image moved = r.paint([](uint32_t x, uint32_t) { return Rgb{x < 68 ? 0.02f : 0.0002f, 0, 0}; });
    CHECK(l.show(scene, moved, {1, 5}, 1, VK_NULL_HANDLE, 1, {4.0f / kW, 0}) == person);
    CHECK(l.show(scene, moved, {1, 5}) != person);
    // One bad pixel stays one.
    const Image bad = r.paint([&](uint32_t x, uint32_t y) { return x == 30 && y == 30 ? Rgb{NAN, NAN, NAN} : halves(x, y); });
    const std::vector<uint8_t> holed = l.show(bad, at_500, {1, 5});
    CHECK(near(at(holed, 40, 30)[1], at(sharp, 40, 30)[1]) && near(at(holed, 32, 34)[1], at(sharp, 32, 34)[1], 12));
    // The game's half of the split view, a scene of another size than the picture, and settings that make no sense.
    const std::vector<uint8_t> split = l.show(scene, at_500, {1, 5}, 2);
    REQUIRE(!split.empty());
    CHECK(at(split, 100, 48)[0] == 0 && at(split, 100, 48)[1] == 255);
    for (uint32_t x = 0; x < 62; ++x) CHECK(near(at(split, x, 48)[1], at(sharp, x, 48)[1]));   // nothing from beyond its edge
    // Whatever lies there, of the picture and of its depth, and in what was kept of the last frame, at sizes that do not divide by two as well.
    for (const auto& [w, h, dw, dh] : {std::array{kW, kH, kW, kH}, {kW, kH, 85u, 63u}, {2 * kW + 2, 2 * kH + 6, kW + 1, kH + 3}}) {
        const Image still = r.paint([](uint32_t, uint32_t) { return Rgb{0, 0, 0}; }, dw, dh);
        std::vector<uint8_t> first;
        for (const float beyond : {0.02f, 500.0f}) {
            ++r.frame;                    // a frame without it: what other pictures left does not count, only what lies beyond the edge in these
            const Image picture = r.paint([&, w = w](uint32_t x, uint32_t y) { const float v = x >= w / 2 ? beyond : y * 7 / h % 2 ? 0.02f : 0.15f; return Rgb{v, v, v}; }, w, h),
                        depth = r.paint([&, dw = dw](uint32_t x, uint32_t y) { return Rgb{x < dw / 2 ? (y * 5 / dh % 2 ? 0.0002f : 0.012f) : beyond > 1 ? 0.1f : 0.0f, 0, 0}; }, dw, dh);
            for (const own::Lens& lens : {own::Lens{1, 5, true}}) {
                const std::vector<uint8_t> px = l.show(picture, depth, lens, 2, still.view, 3);
                REQUIRE(!px.empty() && l.did);
                if (first.empty()) { first = px; continue; }
                int differ = 0;
                for (uint32_t y = 0; y < kH; ++y)
                    for (uint32_t x = 0; x + 1 < kW / 2; ++x) differ += std::memcmp(at(px, x, y), at(first, x, y), 3) != 0;
                if (differ) std::printf("      %ux%u: %d points have something from beyond the edge\n", w, h, differ);
                CHECK_EQ(differ, 0);
            }
        }
    }
    const Image small = r.paint([](uint32_t, uint32_t) { return Rgb{0.0002f, 0, 0}; }, 51, 37), odd = r.paint(halves, 77, 55);
    CHECK(std::abs(width(l.show(scene, small, {1, 5})) - wide) < 0.05f);
    REQUIRE(!l.show(odd, small, {1, 5, true}).empty());
    for (const own::Lens& lens : {own::Lens{1e9f, 0}, own::Lens{1, 1e6f, true}, own::Lens{NAN, 5}}) REQUIRE(!l.show(scene, at_500, lens).empty());
    // Steadied over some frames, with things that move out of the picture.
    const Image still = r.paint([](uint32_t, uint32_t) { return Rgb{0, 0, 0}; }), out = r.paint([](uint32_t x, uint32_t) { return Rgb{x < 40 ? 0.9f : 0.0f, 0.3f, 0}; });
    CHECK(std::abs(width(l.show(scene, at_500, {1, 5}, 1, still.view, 6)) - wide) < 0.05f);
    CHECK(std::abs(width(l.show(scene, at_500, {1, 5}, 1, out.view, 6)) - wide) < 0.05f);
    // Its images go when it was not needed for a while. Those of the other sizes are gone before that.
    r.frame += own::Targets::kFreeAfter;
    REQUIRE(!l.show(scene, at_500, {1, 5}).empty());
    r.targets.end(r.shared, r.frame);
    r.dev->wait_idle();
    r.retired.collect(*r.dev, r.frame + 1000, own::kSlots);
    const uint64_t with = r.dev->memory_stats().bytes;
    l.focus.idle(r.frame + own::Targets::kFreeAfter - 1);
    r.targets.end(r.shared, r.frame + own::Targets::kFreeAfter - 1);
    r.dev->wait_idle();
    r.retired.collect(*r.dev, r.frame + 1000, own::kSlots);
    CHECK(r.dev->memory_stats().bytes == with);
    l.focus.idle(r.frame + own::Targets::kFreeAfter);
    r.targets.end(r.shared, r.frame + own::Targets::kFreeAfter);
    r.retired.collect(*r.dev, r.frame + 2000, own::kSlots);
    CHECK(r.dev->memory_stats().bytes < with);
    REQUIRE(!l.show(scene, at_500, {1, 5}).empty());
    CHECK(l.did);
}

// Only squares of 16 points that have something soft are worked on, which does not show: a few points far away in a sharp wall look the same wherever they
// lie in a square.
NXTEST(focus_in_squares) {
    Rig r;
    REQUIRE(r.make());
    Lensed l(r);
    REQUIRE(l.ok);
    struct Case { own::Lens lens; float hole, wall; int most; };
    // Behind the focus with a small blur; before it, where the blur goes over the wall. There the smaller copies, which do not move by two points, have a share.
    for (const Case& k : {Case{{0.09f, 5}, 0.0002f, 0.02f, 0}, {{1, 5, true}, 0.1f, 0.02f, 1}}) {
        std::vector<uint8_t> first;
        int soft = 0, differ = 0, beside = 0;   // beside: points in another square than the hole's
        for (uint32_t move = 0; move < 16; move += 2) {
            const uint32_t x0 = 48 + move, y0 = 40 + move;
            const Paint lines = [&](uint32_t x, uint32_t y) { const float v = (x + y - 2 * move) % 4 < 2 ? 0.02f : 0.3f; return Rgb{v, v, 0.1f}; };
            const Image depth = r.paint([&](uint32_t x, uint32_t y) { return Rgb{x - x0 < 4 && y - y0 < 4 ? k.hole : k.wall, 0, 0}; });
            const Image scene = r.paint(lines);
            const std::vector<uint8_t> sharp = l.show(scene, depth, {0, 5}), px = l.show(scene, depth, k.lens);
            REQUIRE(!px.empty() && l.did);
            if (first.empty()) first = px;
            for (uint32_t y = 16; y < 72; ++y)
                for (uint32_t x = 24; x < 80; ++x) {
                    const uint8_t *is = at(px, x + move, y + move), *was = at(first, x, y);
                    for (int c = 0; c < 3; ++c) differ += std::abs(is[c] - was[c]) > k.most;
                    const bool changed = std::memcmp(is, at(sharp, x + move, y + move), 3) != 0;
                    soft += changed;
                    beside += changed && ((x + move) / 16 != x0 / 16 || (y + move) / 16 != y0 / 16);
                }
        }
        std::printf("      %d soft points, %d of them in the squares beside; %d are others in another place\n", soft, beside, differ);
        CHECK(soft > 8 * 16 && beside > 16);
        CHECK_EQ(differ, 0);
    }
}

// Working on the soft squares alone looks like working on all of them (Focus::dense). Before each picture there was another one that was bright and soft all
// over, so whatever is read of a place where nothing was done shows. The squares' list goes to the shaders in rows of 64: none, one full row, one more, many rows.
NXTEST(focus_in_squares_as_everywhere) {
    struct Size { uint32_t w, h, scene_w, scene_h; };
    for (const Size& z : {Size{640, 360, 640, 360}, {641, 363, 321, 182}, {640, 360, 214, 120}}) {
        Rig r;
        REQUIRE(r.make(z.w, z.h));
        Lensed l(r);
        REQUIRE(l.ok);
        const auto squares = [&] {
            r.dev->wait_idle();
            Buffer back;
            uint32_t n = ~0u;
            if (r.dev->create_buffer(16, VK_BUFFER_USAGE_TRANSFER_DST_BIT, MemoryUse::Readback, &back, "own test list") != VK_SUCCESS) return n;
            r.dev->submit_once([&](VkCommandBuffer cb) {
                const VkBufferCopy start = {0, 0, 16};
                vkCmdCopyBuffer(cb, l.focus.list().buffer, back.buffer, 1, &start);
            });
            r.dev->invalidate_buffer(back);
            n = static_cast<const uint32_t*>(back.mapped)[3];
            r.dev->destroy_buffer(back);
            return n;
        };
        const Image bright = r.paint([](uint32_t x, uint32_t y) { return Rgb{x % 9 < 4 ? 6.0f : 2.0f, y % 7 < 3 ? 5.0f : 1.0f, 4}; }, z.w, z.h),
                    dark = r.paint([](uint32_t x, uint32_t y) { const float v = (x + y) % 5 < 2 ? 0.02f : 0.1f; return Rgb{v, 0.5f * v, 0.03f}; }, z.w, z.h),
                    far_away = r.paint(flat(0), z.scene_w, z.scene_h);
        // Dots of 2 x 2 points of the scene, 0.02 is at the focus. In steps of 4 groups of 8 points they have nothing in common. Where the scene has all points,
        // each reaches four squares, and the one in the upper right corner a single one that no other reaches.
        const auto dots = [&](uint32_t count, bool corner, float at_focus, float soft) {
            const uint32_t row = (z.scene_w - 16) / 32;
            return r.paint([=](uint32_t x, uint32_t y) {
                const uint32_t i = (y - 16) / 32 * row + (x - 16) / 32;
                const bool dot = x >= 16 && y >= 16 && (x - 16) / 32 < row && i < count && (x - 16) % 32 < 2 && (y - 16) % 32 < 2;
                return Rgb{dot || (corner && x >= z.scene_w - 2 && y < 2) ? soft : at_focus, 0, 0};
            }, z.scene_w, z.scene_h);
        };
        int worst = 0;
        size_t shown = 0;
        for (const own::Lens& lens : {own::Lens{0.09f, 5}, own::Lens{1, 5}, own::Lens{1, 5, true}})
            for (const auto& [count, corner] : {std::pair{0u, false}, {1u, false}, {16u, false}, {16u, true}, {40u, false}, {10000u, true}}) {
                const Image depth = dots(count, corner, 0.02f, lens.front ? 0.1f : 0.0002f);
                std::vector<uint8_t> px[2];
                uint32_t n[2] = {};
                for (const bool dense : {false, true}) {
                    l.focus.dense = true;
                    REQUIRE(!l.show(bright, far_away, {1, 5}).empty());
                    l.focus.dense = dense;
                    px[dense] = l.show(dark, depth, lens);
                    REQUIRE(!px[dense].empty() && l.did);
                    n[dense] = squares();
                }
                l.focus.dense = false;
                int most = 0;
                size_t others = 0;
                for (size_t i = 0; i < px[0].size(); ++i) {
                    const int off = std::abs(px[0][i] - px[1][i]);
                    most = std::max(most, off);
                    others += off != 0;
                }
                if (most) std::printf("      %ux%u, lens %.2f%s, %u dots%s: %u squares of %u, %zu values off by %d at most\n", z.w, z.h, static_cast<double>(lens.size),
                                      lens.front ? " with the near side" : "", count, corner ? " and the corner" : "", n[0], n[1], others, most);
                worst = std::max(worst, most);
                CHECK_EQ(n[1], (z.w + 15) / 16 * ((z.h + 15) / 16));
                CHECK(n[0] <= n[1] && (count || corner ? n[0] > 0 : n[0] == 0));
                if (!count && !corner) CHECK(px[0] == l.show(dark, depth, {0, 5}));
                if (z.scene_w == z.w && lens.size < 0.1f && count == 16) CHECK_EQ(n[0], corner ? 65u : 64u);
                if (count > 16 && !lens.front) CHECK(n[0] > 128);
                if (n[0] > 0) {
                    const std::vector<uint8_t> sharp = l.show(dark, depth, {0, 5});
                    REQUIRE(sharp.size() == px[0].size());
                    int by = 0;
                    for (size_t i = 0; i < px[0].size(); ++i) by = std::max(by, std::abs(px[0][i] - sharp[i]));
                    shown += by > 1;             // by a single step it is rounding, and not on every card
                }
            }
        std::printf("      %ux%u from %ux%u: off by %d at most\n", z.w, z.h, z.scene_w, z.scene_h, worst);
        CHECK_EQ(worst, 0);
        // Of 15 with something soft: the blur is there at all. At full size the dots alone are too weak for the small lens and for the near side.
        std::printf("      blurred by more than a step in %zu of 15\n", shown);
        CHECK(shown >= (z.scene_w == z.w ? 9u : 15u));
    }
}

// Where the softness hardly differs from place to place it is not steadied. That does not show while the focus moves and the picture goes on. Five
// pictures: a slope behind the focus that differs by less than that (0.0003 from one side of a point to the other); one that differs by more (0.0016),
// across and once more down, where every point has to be steadied; and corners and rows of near things before far ones that are as soft as they are. With
// the near side the larger of the two counts, so the smallest change turns such an edge from far to near: there everything is steadied, and without it they
// look different.
NXTEST(focus_steadied_where_it_differs) {
    Rig r;
    REQUIRE(r.make());
    Lensed l(r);
    REQUIRE(l.ok);
    const Image scene = r.paint([](uint32_t x, uint32_t y) { const float v = (x + y) % 4 < 2 ? 0.05f : 0.6f; return Rgb{v, v, 0.2f}; }),
                still = r.paint(flat(0));                 // 0.02 is at the focus, and the softness is 0.1 - 5 times this
    const Image depths[] = {
        r.paint([](uint32_t x, uint32_t) { return Rgb{0.0085f + 0.00003f * static_cast<float>(x), 0, 0}; }),
        r.paint([](uint32_t x, uint32_t) { return Rgb{0.0040f + 0.00016f * std::abs(static_cast<float>(x % 64) - 32), 0, 0}; }),
        r.paint([](uint32_t, uint32_t y) { return Rgb{0.0040f + 0.00016f * std::abs(static_cast<float>(y % 64) - 32), 0, 0}; }),
        r.paint([](uint32_t x, uint32_t y) {
            const float away = 0.0090f + 0.000015f * (static_cast<float>(x) - 64);
            return Rgb{x % 6 < 3 && y % 6 < 3 ? 0.04f - away + 0.00001f * (static_cast<float>(y) - 48) : away, 0, 0};
        }),
        r.paint([](uint32_t, uint32_t y) { return Rgb{y % 6 < 3 ? 0.031f + 0.00001f * (static_cast<float>(y) - 48) : 0.009f, 0, 0}; })};
    constexpr const char* kNames[] = {"a flat slope", "a steep slope across", "a steep slope down", "corners with the near side", "rows with the near side", "rows before what stays sharp"};
    constexpr int kMost[] = {3, 0, 0, 0, 0, 0};     // 3: 0.0125 of the way from the darker light to the mean of both are two steps, and the rounding
    const bool intel = r.dev->properties().vendorID == 0x8086;     // its cards round one step the other way in the last picture
    for (int k = 0; k < 6; ++k) {
        std::vector<uint8_t> px[3];           // the last one is not steadied at all
        for (int way = 0; way < (k >= 3 ? 3 : 2); ++way) {
            l.focus.dense = way == 1;         // the last step takes the focus back at once, so that what is steadied lags behind
            for (int i = 0; i < 22; ++i) px[way] = l.show(scene, depths[std::min(k, 4)], {0.1f, 5 + 0.02f * static_cast<float>(i % 7), k == 3 || k == 4}, 1, way == 2 ? VK_NULL_HANDLE : still.view);
            REQUIRE(!px[way].empty() && l.did);
            l.focus.idle(r.frame + own::Targets::kFreeAfter);   // what was kept goes
            r.frame += own::Targets::kFreeAfter;
        }
        l.focus.dense = false;
        int most = 0, loose = 0;
        for (size_t i = 0; i < px[0].size(); ++i) {
            most = std::max(most, std::abs(px[0][i] - px[1][i]));
            if (k >= 3) loose = std::max(loose, std::abs(px[0][i] - px[2][i]));
        }
        std::printf("      %s: off by %d at most\n", kNames[k], most);
        CHECK(most <= (intel && k == 5 ? 1 : kMost[k]));
        if (k >= 3) std::printf("      not steadied: off by %d\n", loose);
        if (k >= 3) CHECK(loose > 8);
    }
}

// The softness of a thin lens is the size times (1 - the focus / the distance), whichever numbers it comes from: ten metres away with a lens of 0.4 that is
// focused on five it is 0.2.
NXTEST(focus_by_distance) {
    Rig r;
    REQUIRE(r.make());
    Lensed l(r);
    REQUIRE(l.ok);
    constexpr uint32_t kTimes = 4;            // of the shown picture's size, so that a small blur is some pixels wide
    const Image scene = r.paint([](uint32_t x, uint32_t y) { const float v = (x / 24 + y / 24) % 2 ? 0.02f : 0.15f; return Rgb{v, v, v}; }, kW * kTimes, kH * kTimes);
    const auto at_distance = [&](float z) { return r.paint([z](uint32_t, uint32_t) { return Rgb{z > 0 ? 0.1f / z : 0.0f, 0, 0}; }); };
    const Image ten = at_distance(10), twenty = at_distance(20), sky = at_distance(0);
    const auto sharp = l.show(scene, sky, {0, 5}), want = l.show(scene, ten, {0.4f, 5});
    REQUIRE(!sharp.empty() && !want.empty());
    const auto apart = [&](const std::vector<uint8_t>& px) {   // from `want`: the most, and in all
        std::pair<int, int64_t> d = {px.size() == want.size() ? 0 : 255, 0};
        for (size_t i = 0; i < std::min(px.size(), want.size()); ++i) {
            const int by = std::abs(px[i] - want[i]);
            d.first = std::max(d.first, by);
            d.second += by;
        }
        return d;
    };
    for (const auto& [depth, lens] : {std::pair{&sky, own::Lens{0.2f, 5}}, {&twenty, own::Lens{0.8f / 3, 5}}, {&ten, own::Lens{0.25f, 2}}}) CHECK(apart(l.show(scene, *depth, lens)).first <= 1);
    // A colour outside BT.709 stays what it is, seen in an HDR10 picture.
    l.out.encoding = own::Output::Encoding::Pq;
    const Image blue = r.paint([](uint32_t, uint32_t) { return Rgb{-0.1f, 0.3f, 0.5f}; }), far = at_distance(0);
    const auto as_it_is = l.show(blue, far, {0, 5}), blurred = l.show(blue, far, {0.4f, 5});
    l.out = {};
    REQUIRE(!as_it_is.empty() && as_it_is.size() == blurred.size());
    int most = 0;
    for (size_t i = 0; i < blurred.size(); ++i) most = std::max(most, std::abs(blurred[i] - as_it_is[i]));
    CHECK(most <= 1);
    // Neither none, nor half, nor twice of it, nor what the distances the other way round would give.
    const auto none = apart(sharp), half = apart(l.show(scene, sky, {0.1f, 5})), twice = apart(l.show(scene, sky, {0.4f, 5})), other = apart(l.show(scene, at_distance(5), {0.4f, 10}));
    std::printf("      softness 0.2: apart from none %d, from half %d, from twice %d, the other way round %d\n", none.first, half.first, twice.first, other.first);
    for (const auto& d : {none, half, twice, other}) CHECK(d.first >= 4 && d.second > 10000);
    CHECK(other == none);                     // nearer than the focus, and only what is behind it gets soft
}

// What is nearer than the focus gets soft beyond its edge too: by 0.0138889 of the picture's width to the sides, and by 0.0135407 of its height up and
// down, so less far in a wide picture. As soon as one of the 22 places around a point is in it, the point is blurred.
NXTEST(focus_beyond_a_near_edge) {
    constexpr uint32_t kWide = 1280, kHigh = 720;
    Rig r;
    REQUIRE(r.make(kWide, kHigh));
    Lensed l(r);
    REQUIRE(l.ok);
    const Image scene = r.paint([](uint32_t x, uint32_t y) { const float v = (x + y) % 4 < 2 ? 0.05f : 0.6f; return Rgb{v, v, v}; }, kWide, kHigh),
                depth = r.paint([](uint32_t x, uint32_t y) { return Rgb{x >= 440 && x < 840 && y >= 260 && y < 460 ? 0.1f : 0.02f, 0, 0}; }, kWide, kHigh);   // one metre away, and five
    const auto sharp = l.show(scene, depth, {1, 5}), soft = l.show(scene, depth, {1, 5, true});
    REQUIRE(sharp.size() == size_t{kWide} * kHigh * 4 && soft.size() == sharp.size());
    const auto differs = [&](uint32_t x, uint32_t y) { return std::abs(soft[(size_t{y} * kWide + x) * 4] - sharp[(size_t{y} * kWide + x) * 4]) > 8; };
    const auto reach = [&](int x, int y, int dx, int dy) {   // from this edge outwards, up to the last blurred one
        int last = 0;
        for (int i = 0; i < 60; ++i)
            if (differs(static_cast<uint32_t>(x + i * dx), static_cast<uint32_t>(y + i * dy))) last = i + 1;
        return last;
    };
    const int left = reach(439, 360, -1, 0), right = reach(840, 360, 1, 0), up = reach(640, 259, 0, -1), down = reach(640, 460, 0, 1);
    std::printf("      reaches %d and %d to the sides, %d up and %d down\n", left, right, up, down);
    // The blurred picture has half the size and is read between its points: two of the shown ones more or less.
    for (const int at : {left, right}) CHECK(std::abs(static_cast<float>(at) - 0.0138889f * kWide) <= 2);
    for (const int at : {up, down}) CHECK(std::abs(static_cast<float>(at) - 0.0135407f * kHigh) <= 2);
}

// A blur's middle point is read sharp, however wide the blur is: of 22 points it alone meets a small light, and that has to be seen there.
NXTEST(focus_with_a_sharp_middle) {
    constexpr uint32_t kWide = 1280, kHigh = 720;
    constexpr float kLight = 4;
    Rig r;
    REQUIRE(r.make(kWide, kHigh));
    Lensed l(r);
    REQUIRE(l.ok);
    const Image scene = r.paint([](uint32_t x, uint32_t y) { const float v = x >= 638 && x < 644 && y >= 358 && y < 364 ? kLight : 0.0f; return Rgb{v, v, v}; }, kWide, kHigh),
                far = r.paint([](uint32_t, uint32_t) { return Rgb{0, 0, 0}; }, kWide, kHigh);
    const auto px = l.show(scene, far, {1, 5});
    REQUIRE(px.size() == size_t{kWide} * kHigh * 4);
    const int middle = px[(size_t{361} * kWide + 641) * 4 + 1], beside = px[(size_t{361} * kWide + 651) * 4 + 1], least = static_cast<int>(srgb(kLight / 22 / l.e.tone.white));
    std::printf("      the middle %d, at least %d; beside it %d\n", middle, least, beside);
    CHECK(middle >= least - 1 && middle < 2 * least);
    CHECK(beside < middle - 8);
}

// The three steps of the focus blur once more, for a wall at the focus before a bright sky: how bright each row is, also those of the wall's rim. The
// blur's radius is the softness times a 72nd of the picture's width, which is here 1.19, 0.95 and 0.59 points of the half picture. A wall nearer than the
// focus stays sharp too, and less of the sky gets over its edge as long as the wall is further from being sharp than the sky is.
NXTEST(focus_by_its_steps) {
    Rig r;
    REQUIRE(r.make());
    Lensed l(r);
    REQUIRE(l.ok);
    constexpr int kHalf = kH / 2;
    constexpr float kSky = 0.5f, kWall = 0.02f;
    using Rows = std::array<float, kH>;
    using Half = std::array<float, kHalf>;
    const auto wall = [](int y) { return y >= 29 && y < 67; };
    const auto read = [](const Half& from, float at) {   // at: in points, a point's middle is at a half
        at = std::clamp(at, 0.5f, kHalf - 0.5f) - 0.5f;
        const int a = static_cast<int>(at), b = std::min(a + 1, kHalf - 1);
        return from[a] + (from[b] - from[a]) * (at - static_cast<float>(a));
    };
    const auto shown = [&](float v) { return srgb(v / l.e.tone.white); };
    // times: of the radius that it has to be.
    const auto by_the_steps = [&](float softness, float exposure, float times = 1, float before = 0) {   // before: the wall's softness, 0 or negative
        Half light, soft, blurred;
        for (int j = 0; j < kHalf; ++j) {
            float sum = 0, weights = 0, most = 0, least = 0;
            for (int y = 2 * j; y < 2 * j + 2; ++y) {
                const float s = wall(y) ? before : softness, v = wall(y) ? kWall : kSky, w = (std::abs(s) + 0.02f) / (1 + exposure * v);
                most = std::max(most, s);
                least = std::min(least, s);
                sum += w * v;
                weights += w;
            }
            light[j] = sum / weights;
            soft[j] = most > -least ? most : 0.0f;
        }
        for (int j = 0; j < kHalf; ++j) {
            blurred[j] = light[j];
            if (soft[j] <= 0.02f) continue;
            const float radius = times * soft[j] * kHalf * 16 / 9 / 72, middle = static_cast<float>(j) + 0.5f;
            for (int i = 0; i < 7; ++i) blurred[j] += read(light, middle + std::sin(6.2831853f * static_cast<float>(i) / 7) * radius * 8 / 15);
            for (int i = 0; i < 14; ++i) blurred[j] += read(light, middle + std::sin(6.2831853f * static_cast<float>(i) / 14) * radius);
            blurred[j] /= 22;
        }
        Rows rows;
        for (int y = 0; y < static_cast<int>(kH); ++y) {
            const float at_half = (static_cast<float>(y) + 0.5f) / 2, a = (read(soft, at_half - 0.5f) + read(soft, at_half + 0.5f)) / 2,
                        t = std::clamp((a - 0.02f) / 0.06f, 0.0f, 1.0f), share = t * t * (3 - 2 * t), sharp = wall(y) ? kWall : kSky;
            rows[y] = shown(sharp + ((read(blurred, at_half - 0.5f) + read(blurred, at_half + 0.5f)) / 2 - sharp) * share);
        }
        return rows;
    };
    const auto apart = [](const Rows& a, const Rows& b) {
        float most = 0;
        for (size_t y = 0; y < kH; ++y) most = std::max(most, std::abs(a[y] - b[y]));
        return most;
    };
    const Image scene = r.paint([&](uint32_t, uint32_t y) { const float v = wall(static_cast<int>(y)) ? kWall : kSky; return Rgb{v, v, v}; });
    // The focus is five metres away. behind: how far the sky is, 0 for no end. wall: how far the wall is, and before its softness.
    struct Case { float behind, size, softness, exposure, wall = 5, before = 0; };
    for (const Case& k : {Case{0, 1, 1, 1}, {10, 1.6f, 0.8f, 1}, {10, 1, 0.5f, 1}, {10, 1, 0.5f, 20}, {10, 1, 0.5f, 1, 2.5f, -1}, {10, 1, 0.5f, 1, 4, -0.25f}}) {
        const Image depth = r.paint([&](uint32_t, uint32_t y) { return Rgb{wall(static_cast<int>(y)) ? 0.1f / k.wall : k.behind > 0 ? 0.1f / k.behind : 0.0f, 0, 0}; });
        l.exposure = k.exposure;
        const auto px = l.show(scene, depth, {k.size, 5});
        REQUIRE(!px.empty());
        const Rows want = by_the_steps(k.softness, k.exposure, 1, k.before);
        Rows is;
        for (uint32_t y = 0; y < kH; ++y) is[y] = static_cast<float>(at(px, 64, y)[1]);
        std::printf("      softness %.1f, the wall's %.2f, exposure %.0f: off by %.2f steps at most; row 31 %.0f (%.1f), row 64 %.0f (%.1f)\n", static_cast<double>(k.softness),
                    static_cast<double>(k.before), static_cast<double>(k.exposure), static_cast<double>(apart(is, want)), static_cast<double>(is[31]), static_cast<double>(want[31]),
                    static_cast<double>(is[64]), static_cast<double>(want[64]));
        CHECK(apart(is, want) <= 1);          // half a step from the eight bits, the rest from the sampler's eight bits between two points
        // What that tells apart: half and twice the radius, and with a high exposure the weight of bright points.
        if (k.before < 0) {
            const Rows at_focus = by_the_steps(k.softness, k.exposure);              // as if the wall were there
            CHECK(apart(want, at_focus) > 2);
            if (k.before < -k.softness)
                for (const int y : {29, 66}) CHECK(want[y] - shown(kWall) < 0.7f * (at_focus[y] - shown(kWall)));
            for (int y = 32; y < 64; ++y) CHECK(std::abs(want[y] - shown(kWall)) < 0.01f);
            continue;
        }
        CHECK(apart(want, by_the_steps(k.softness, k.exposure, 0.5f)) > 2 && apart(want, by_the_steps(k.softness, k.exposure, 2)) > 2);
        if (k.exposure > 1) CHECK(apart(want, by_the_steps(k.softness, 0)) > 2);
        for (const int y : {31, 64}) CHECK(want[y] > shown(kWall) + 5);          // the rim shows there
        for (int y = 32; y < 64; ++y) CHECK(std::abs(want[y] - shown(kWall)) < 0.01f);
    }
}

// ---- The sky and the fog, drawn by the whole renderer -------------------------------------------------------------------------
namespace {
constexpr uint64_t kBase = 0x5000000000ull;   // the made-up address of the test's geometry buffer
struct Wall {                             // a unit square around the origin, facing the camera
    float v[4][3] = {{-1, -1, 0}, {1, -1, 0}, {-1, 1, 0}, {1, 1, 0}};
    uint16_t list[6] = {0, 1, 2, 2, 1, 3};
};
Buffer g_wall;
own::Range resolve(uint64_t address, uint64_t bytes, bool) {
    if (address < kBase || address - kBase + bytes > sizeof(Wall)) return {};
    return {g_wall.buffer, address - kBase, true};
}

VkImageView g_place = VK_NULL_HANDLE;     // the cube with the light around the place, number 7
VkImageView place_cube(uint64_t handle) { return handle == 7 ? g_place : VK_NULL_HANDLE; }
struct World {
    Rig& r;
    own::Renderer own;
    bool ok = false;
    explicit World(Rig& rig, std::unique_ptr<own::Part> more = nullptr) : r(rig) {
        const Wall w;
        if (more) own.add(std::move(more));
        ok = own.init(*r.dev, place_cube) && r.dev->create_buffer(sizeof w, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT, MemoryUse::Upload, &g_wall,
                                                      "own test wall") == VK_SUCCESS;
        if (!ok) return;
        std::memcpy(g_wall.mapped, &w, sizeof w);
        r.dev->flush_buffer(g_wall);
    }
    ~World() {
        r.dev->wait_idle();
        own.shutdown();
        r.dev->destroy_buffer(g_wall);
        g_wall = {};
    }
    // The camera is at (0, 2, 0) and looks along -z with a right angle from edge to edge. A wall stands at `distance`, `half` high and wide.
    const float* camera = nullptr;            // another one
    own::ResolveTexture texture = nullptr;
    std::shared_ptr<const own::Light> light;
    std::vector<own::Crowd> crowds;
    std::vector<own::LightSheet> sheets;
    std::shared_ptr<own::Sight> sight;        // what hides ground
    own::SurfaceSettings surfaces;            // dark corners and short shadows
    float time = 0;
    float near_fade[2] = {};                  // own::Scene's
    VkExtent2D size = {kW, kH};            // of the picture that is made. It is shown with kW by kH
    int frames = 5;                           // of one picture, the last is shown
    float mark[2] = {};                    // how far away and how large (half its side) a mark on an opening is. 0: there is none
    bool cut_spot = false;
    bool solid = true;                        // false: there is no wall, and the scene is an open view (own::open_view)
    std::vector<std::array<float, 4>> bars;   // the wall is these instead: middle and half the size, to the side and up, in shares of half the picture
    std::vector<std::array<float, 5>> posts;  // like bars, with their own distance before that: these stand there as well
    std::vector<uint8_t> show(const own::Effects& e, float distance, float half, bool top_first = true, bool split = false) {
        auto world = std::make_shared<own::Scene>();
        const float m[16] = {1, 0, 0, 0, 0, 1, 0, -2, 0, 0, 0, 0.1f, 0, 0, -1, 0};
        std::copy_n(camera ? camera : m, 16, world->view_projection);
        own::Geometry g;
        g.index_address = kBase + offsetof(Wall, list);
        g.index_count = 6;
        g.position = {kBase, sizeof(Wall::v), 12, VK_FORMAT_R32G32B32_SFLOAT};
        own::Instance o;
        o.world[0] = o.world[5] = half;
        o.world[7] = 2;
        o.world[10] = 1;
        o.world[11] = -distance;
        world->draws.push_back({g, 0, static_cast<uint32_t>(std::max(bars.size(), size_t{1}) + posts.size())});
        if (bars.empty()) world->instances.push_back(o);
        for (const auto& [x, y, wide, high] : bars) {
            own::Instance bar = o;
            bar.world[0] = wide * distance;
            bar.world[5] = high * distance;
            bar.world[3] = x * distance;
            bar.world[7] = 2 + y * distance;
            world->instances.push_back(bar);
        }
        for (const auto& [away, x, y, wide, high] : posts) {
            own::Instance post = o;
            post.world[0] = wide * away;
            post.world[5] = high * away;
            post.world[3] = x * away;
            post.world[7] = 2 + y * away;
            post.world[11] = -away;
            world->instances.push_back(post);
        }
        if (!solid) world->draws.clear();
        world->open = !solid;
        world->crowds = crowds;
        world->sheets = sheets;
        world->sight = sight;
        world->surfaces = surfaces;
        world->time = time;
        std::copy_n(near_fade, 2, world->near_fade);
        if (mark[1] > 0) {
            o.world[0] = o.world[5] = mark[1];
            o.world[11] = -mark[0];
            world->openings.push_back({g, static_cast<uint32_t>(world->instances.size()), 1});
            world->instances.push_back(o);
        }
        own::FrameScene s;
        s.world = world;
        s.light = light;
        if (cut_spot) {
            world->cut = true;
            s.light = std::make_shared<own::Light>();
        }
        s.effects = std::make_shared<own::Effects>(e);
        std::vector<uint8_t> px;
        uint32_t w = 0, h = 0;
        for (int i = 0; i < frames; ++i) {
            FrameInfo fi;
            if (!r.rend->begin_frame(&fi)) return {};
            if (i == frames - 1) r.rend->capture_next_frame(&px, &w, &h);
            const uint64_t asked = own::orders_asked();
            VkImageView v;
            if (cut_spot && split) {
                const auto* between = own.scene(fi.cmd, fi.slot, s, size, top_first, r.game.view, resolve, texture);
                CHECK(between && between->exposure_buffer && between->exposure == 0);
                v = between ? own.finish(fi.cmd) : VK_NULL_HANDLE;
            } else v = own.record(fi.cmd, fi.slot, s, size, top_first, split ? r.game.view : VK_NULL_HANDLE, resolve, texture);
            r.pass.record(fi.cmd, fi.view, fi.extent, v ? v : r.game.view, size, nullptr, false);
            r.rend->end_frame();
            if (made_since(asked)) { --i; continue; }
            if (!v) return {};
        }
        return px;
    }
};
constexpr float kUnit = 2300 / 3.14159265f;   // the game's light for 1 in the scene, with our stand-in light
float shown_light(float v, const own::Effects& e) { return srgb(curve(v, e.tone, e.tone.white) / e.tone.white); }   // of the scene
float shown(float light, const own::Effects& e) { return srgb(curve(light / kUnit, e.tone, e.tone.white) / e.tone.white); }
}  // namespace

NXTEST(sky) {
    Rig r;
    REQUIRE(r.make());
    World w(r);
    REQUIRE(w.ok);
    own::Effects e = plain_exposure();
    e.sky.ramp = {{60, 60, 60}, {180, 180, 180}, {300, 300, 300}, {420, 420, 420}};   // darkest straight up
    const auto light = [](float x, float y) {   // of the direction through the pixel's middle
        const float dx = (x + 0.5f) / kW * 2 - 1, dy = 1 - (y + 0.5f) / kH * 2, up = dy / std::sqrt(1 + dx * dx + dy * dy);
        return 60 + 120 * std::clamp((0.5f - 0.5f * up) * 4 - 0.5f, 0.0f, 3.0f);
    };
    const std::vector<uint8_t> px = w.show(e, 10, 2);
    REQUIRE(!px.empty());
    for (const auto& [x, y] : {std::pair{64, 2}, {64, 93}, {2, 2}, {125, 48}, {20, 70}}) CHECK(near(at(px, x, y)[1], shown(light(x, y), e), 2));
    const std::vector<uint8_t> turned = w.show(e, 10, 2, false);   // the first row is the bottom
    REQUIRE(!turned.empty());
    CHECK(near(at(turned, 64, 93)[1], shown(light(64, 2), e), 2));
    // The wall covers it. With another sky it looks the same.
    own::Effects other = e;
    for (auto& c : other.sky.ramp) c = in_scene({0, 0, 500});
    const std::vector<uint8_t> blue = w.show(other, 10, 2);
    REQUIRE(!blue.empty());
    CHECK(std::equal(at(px, 64, 48), at(px, 64, 48) + 3, at(blue, 64, 48)));
    CHECK(at(blue, 64, 2)[0] < 3 && near(at(blue, 64, 2)[2], shown(500, e), 3));

    // The sun: in its direction only, of its size, and behind what is solid.
    own::Effects sun = e;
    const float direction[3] = {0.5f, 0.5f, -1}, length = std::sqrt(1.5f);
    for (int i = 0; i < 3; ++i) {
        sun.sky.sun_direction[i] = direction[i] / length;
        sun.sky.sun_color[i] = 50000;
    }
    sun.sky.sun_size = 0.06f;
    const std::vector<uint8_t> day = w.show(sun, 10, 2), behind = w.show(sun, 10, 9);
    REQUIRE(!day.empty() && !behind.empty());
    CHECK_EQ(at(day, 96, 24)[1], 255);
    CHECK(at(day, 96, 34)[1] == at(px, 96, 34)[1] && at(day, 31, 24)[1] == at(px, 31, 24)[1] && at(day, 96, 71)[1] == at(px, 96, 71)[1]);
    CHECK(at(behind, 96, 24)[1] < 250);
    const std::vector<uint8_t> split = w.show(sun, 10, 2, true, true);
    REQUIRE(!split.empty());
    CHECK(at(split, 96, 24)[0] == 0 && at(split, 96, 24)[1] == 255 && at(split, 20, 70)[1] == at(px, 20, 70)[1]);
}

NXTEST(focus_in_the_world) {
    Rig r;
    REQUIRE(r.make());
    World w(r);
    REQUIRE(w.ok);
    own::Effects e = plain_exposure();
    e.sky.ramp = {{60, 60, 60}, {60, 60, 60}};
    own::Effects on_it = e, before_it = e;
    on_it.lens = {1, 10};
    before_it.lens = {1, 1};
    for (const bool top_first : {true, false}) {
        const std::vector<uint8_t> plain = w.show(e, 10, 4, top_first), wall = w.show(on_it, 10, 4, top_first), soft = w.show(before_it, 10, 4, top_first);
        REQUIRE(!plain.empty() && !wall.empty() && !soft.empty());
        // The wall reaches from 38.4 to 89.6 and from 28.8 to 67.2. It stays sharp when the camera is focused on it, but for a rim: a point of the
        // half picture that holds the edge is as soft as the softest in it (rows 28 and 66), and shows on the pixels up to three away, as in the game
        // (focus_by_its_steps has their brightness).
        int off = 0, edge = 0;
        for (uint32_t y = 32; y < 64; ++y)
            for (uint32_t x = 41; x < 88; ++x) off = std::max(off, std::abs(at(wall, x, y)[1] - at(plain, x, y)[1]));
        for (uint32_t x = 30; x < 50; ++x) edge += std::abs(at(soft, x, 48)[1] - at(plain, x, 48)[1]);
        CHECK_EQ(off, 0);
        CHECK(edge > 20);
        CHECK(near(at(soft, 64, 48)[1], at(plain, 64, 48)[1]) && near(at(soft, 5, 5)[1], at(plain, 5, 5)[1]));
    }
    // Fog goes on before it, and the game's half stays.
    before_it.fog.ramp = {{0, 0, 480}, {0, 0, 480}};
    before_it.fog.start = 1;
    before_it.fog.end = 110;
    const std::vector<uint8_t> split = w.show(before_it, 10, 4, true, true);
    REQUIRE(!split.empty());
    CHECK(at(split, 96, 24)[0] == 0 && at(split, 96, 24)[1] == 255);
}

NXTEST(clouds) {
    Rig r;
    REQUIRE(r.make());
    World w(r);
    REQUIRE(w.ok);
    // Clouds between the directions -x and -z, which is the left half of what the camera sees, and none elsewhere.
    static VkImageView map;
    map = r.paint([](uint32_t x, uint32_t) { return x >= 64 && x < 96 ? Rgb{0.5f, 0, 0} : Rgb{0, 0, 0}; }, 128, 32).view;
    static uint32_t asked;
    asked = 0;
    w.texture = [](uint64_t handle) { return ++asked, handle == 7 ? own::Picture{map, VK_NULL_HANDLE, 1} : own::Picture{}; };
    own::Effects clear = plain_exposure();
    clear.sky.ramp = {{200, 200, 200}, {200, 200, 200}};
    own::Effects e = clear;
    e.sky.clouds.map = 7;
    for (float& v : e.sky.clouds.light_color) v = 2000;
    const std::vector<uint8_t> none = w.show(clear, 10, 1), some = w.show(e, 10, 1);
    REQUIRE(!none.empty() && !some.empty());
    CHECK_EQ(asked, 5u);                      // once a frame, and never without clouds
    // Half covered. The light is dimmed in four steps to where the same cloud lies.
    const float through = std::pow(0.707f, 4.0f), light = through + 0.02f * (1 - through);
    CHECK(near(at(some, 20, 20)[1], shown(0.5f * 200 + 0.5f * light * 2000, e), 3));
    CHECK(at(some, 108, 20)[1] == at(none, 108, 20)[1] && at(some, 20, 80)[1] == at(none, 20, 80)[1]);   // not on the right, not below the horizon
    // More of it, seen through, only high up, of another kind, and without its picture.
    own::Effects dense = e, open = e, high = e, other = e, missing = e;
    dense.sky.clouds.density = 8;
    open.sky.clouds.sky_behind = 1;
    high.sky.clouds.below = 0;
    high.sky.clouds.low = 0.3f;
    high.sky.clouds.high = 0.4f;
    other.sky.clouds.weights[0] = 0;
    other.sky.clouds.weights[1] = 1;
    missing.sky.clouds.map = 8;
    CHECK(near(at(w.show(dense, 10, 1), 20, 20)[1], shown(light * 2000, e), 3));
    CHECK(near(at(w.show(open, 10, 1), 20, 20)[1], shown(200 + 0.5f * light * 2000, e), 3));
    const std::vector<uint8_t> h = w.show(high, 10, 1);
    REQUIRE(!h.empty());
    CHECK(at(h, 20, 44)[1] == at(none, 20, 44)[1] && near(at(h, 40, 4)[1], at(some, 40, 4)[1]));
    CHECK(w.show(other, 10, 1) == none);
    CHECK(w.show(missing, 10, 1) == none);
    // A cover of more than 1: added to the sky it is as much brighter, else the sky is taken away more than once, and what is dark ends at black.
    own::Effects thick = e;
    thick.sky.clouds.above = thick.sky.clouds.below = 3;                      // 1.5 with half of it covered
    for (float& v : thick.sky.clouds.light_color) v = 600;
    CHECK(near(at(w.show(thick, 10, 1), 20, 20)[1], shown(std::max(-0.5f * 200 + 1.5f * light * 600, 0.0f), e), 3));
    thick.sky.clouds.sky_behind = 1;
    CHECK(near(at(w.show(thick, 10, 1), 20, 20)[1], shown(200 + 1.5f * light * 600, e), 3));
    thick.sky.clouds.sky_behind = 0;
    thick.sky.clouds.light_color[0] = 2000;
    for (int k : {1, 2}) thick.sky.clouds.light_color[k] = 0;
    thick.tone.wide = false;                              // each channel on its own
    const std::vector<uint8_t> reddish = w.show(thick, 10, 1);
    REQUIRE(!reddish.empty());
    std::printf("      thick clouds in red: %d (%.1f), green %d\n", at(reddish, 20, 20)[0], static_cast<double>(shown(-0.5f * 200 + 1.5f * light * 2000, e)), at(reddish, 20, 20)[1]);
    CHECK(near(at(reddish, 20, 20)[0], shown(-0.5f * 200 + 1.5f * light * 2000, e), 3) && at(reddish, 20, 20)[1] == 0);
    // The light around the moon shows on them too, also when it has no colour of its own.
    own::Effects moonlit = e;
    moonlit.sky.moon.direction[1] = 0.4472136f;
    moonlit.sky.moon.direction[2] = -0.8944272f;
    moonlit.sky.moon.halo_cosine = 0;
    moonlit.sky.moon.halo.fill(1);
    for (float& v : moonlit.sky.clouds.moon_color) v = 1000;
    const std::vector<uint8_t> m = w.show(moonlit, 10, 1);
    REQUIRE(!m.empty());
    CHECK(near(at(m, 20, 20)[1], shown(0.5f * 200 + 0.5f * light * 3000, e), 3) && at(m, 108, 20)[1] == at(none, 108, 20)[1]);
    // The wind moves them, by the game's clock alone: while it stands still they do too, and after a whole turn they are where they were.
    own::Effects moving = e;
    moving.sky.clouds.flow[0] = -1;
    moving.sky.clouds.speed = 0.5f;
    const std::vector<uint8_t> start = w.show(moving, 10, 1);
    REQUIRE(!start.empty());
    CHECK(w.show(moving, 10, 1) == start);
    w.time = 0.5f;
    const std::vector<uint8_t> later = w.show(moving, 10, 1);
    CHECK(!later.empty() && later != start);
    CHECK(w.show(moving, 10, 1) == later);
    w.time = 4;
    CHECK(w.show(moving, 10, 1) == start);
    // Wisps as thin as two points of the largest pictures are there as well.
    map = r.paint([](uint32_t, uint32_t y) { return (y + 1) / 2 % 2 ? Rgb{0, 0, 0} : Rgb{1, 0, 0}; }, 2048, 1024).view;
    w.texture = [](uint64_t handle) { return handle == 7 ? own::Picture{map, VK_NULL_HANDLE, 2} : own::Picture{}; };
    const std::vector<uint8_t> thin = w.show(e, 10, 1);
    REQUIRE(!thin.empty());
    int seen = 0;
    for (uint32_t x = 0; x < 128; ++x)
        for (uint32_t y = 0; y < 40; ++y) seen += at(thin, x, y)[1] > at(none, x, y)[1] + 20;
    CHECK(seen > 128 * 40 / 4);
}

// The clouds' light is kept from frame to frame. New content in the same picture, as another sky's at the same place in memory, is seen in the next one.
NXTEST(clouds_written_anew) {
    Rig r;
    REQUIRE(r.make());
    World w(r);
    REQUIRE(w.ok);
    const auto left = [](uint32_t x, uint32_t) { return x >= 64 && x < 96 ? Rgb{0.5f, 0, 0} : Rgb{0, 0, 0}; };
    const Image map = r.paint(left, 128, 32);
    REQUIRE(map);
    static own::Picture picture;
    picture = {map.view, VK_NULL_HANDLE, 1, 1};
    w.texture = [](uint64_t) { return picture; };
    own::Effects e = plain_exposure();
    e.sky.ramp = {{200, 200, 200}, {200, 200, 200}};
    const std::vector<uint8_t> none = w.show(e, 10, 1);
    e.sky.clouds.map = 7;
    for (float& v : e.sky.clouds.light_color) v = 2000;
    const std::vector<uint8_t> before = w.show(e, 10, 1);
    REQUIRE(!none.empty() && !before.empty());
    CHECK(at(before, 20, 20)[1] > at(none, 20, 20)[1] + 20);
    r.paint([](uint32_t, uint32_t) { return Rgb{0, 0, 0}; }, 128, 32, 0, &map);
    CHECK(w.show(e, 10, 1) == before);        // nobody said so: what is kept serves on
    picture.content = 2;
    CHECK(w.show(e, 10, 1) == none);
    r.paint(left, 128, 32, 0, &map);
    picture.content = 3;
    CHECK(w.show(e, 10, 1) == before);
}

NXTEST(fog) {
    Rig r;
    REQUIRE(r.make());
    World w(r);
    REQUIRE(w.ok);
    own::Effects clear = plain_exposure();
    clear.sky.ramp = {{500, 500, 500}, {500, 500, 500}};
    own::Effects e = clear;
    e.fog.ramp = in_scene(own::Ramp{{0, 0, 480}, {0, 0, 480}});
    e.fog.start = 10;
    e.fog.end = 110;
    const std::vector<uint8_t> none = w.show(clear, 60, 40), half = w.show(e, 60, 40), all = w.show(e, 200, 150), near_by = w.show(e, 9, 5),
                               near_clear = w.show(clear, 9, 5);
    REQUIRE(!none.empty() && !half.empty() && !all.empty() && !near_by.empty() && !near_clear.empty());
    CHECK(near(at(half, 64, 2)[0], shown(500, e), 2));              // the sky has none
    CHECK(at(half, 64, 48)[0] < at(none, 64, 48)[0] - 10 && at(half, 64, 48)[0] > 20);
    CHECK(at(half, 95, 48)[0] < at(half, 64, 48)[0]);                 // by distance, not by depth: more towards the wall's edge
    CHECK(at(all, 64, 48)[0] < 3 && near(at(all, 64, 48)[2], shown(480, e), 3));
    CHECK(std::equal(at(near_by, 64, 48), at(near_by, 64, 48) + 3, at(near_clear, 64, 48)));   // before its start
    own::Effects odd = e;                         // an end before the start: thick here and none far away. Both in one place: a step
    std::swap(odd.fog.start, odd.fog.end);
    const std::vector<uint8_t> here = w.show(odd, 9, 5), away = w.show(odd, 200, 150), away_clear = w.show(clear, 200, 150);
    odd.fog.start = odd.fog.end = 50;
    const std::vector<uint8_t> behind = w.show(odd, 60, 40), before = w.show(odd, 9, 5);
    REQUIRE(!here.empty() && !away.empty() && !away_clear.empty() && !behind.empty() && !before.empty());
    CHECK(near(at(here, 64, 48)[2], shown(480, e), 3) && std::equal(at(away, 64, 48), at(away, 64, 48) + 3, at(away_clear, 64, 48)));
    CHECK(near(at(behind, 64, 48)[2], shown(480, e), 3) && std::equal(at(before, 64, 48), at(before, 64, 48) + 3, at(near_clear, 64, 48)));
    // The curve, and what is done to the result where the fog is complete.
    own::Effects curved = e;
    curved.fog.curve = {{0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {1, 1, 1}};
    curved.fog.extra_stops = -1;
    curved.fog.brightness = 0.5f;
    curved.fog.saturation = 0;
    const std::vector<uint8_t> c = w.show(curved, 60, 5), d = w.show(curved, 200, 150), f = w.show(clear, 60, 5), g = w.show(curved, 200, 150, false);
    REQUIRE(!c.empty() && !d.empty() && !f.empty());
    CHECK(near(at(c, 64, 48)[0], at(f, 64, 48)[0], 2));
    const float grey = shown(0.8955953f * 120, e);   // no saturation is the largest value as BT.2020 has it: that of the picture's space
    CHECK(near(at(d, 64, 48)[2], grey, 3) && near(at(d, 64, 48)[0], grey, 3));
    CHECK(near(at(g, 64, 48)[2], at(d, 64, 48)[2]));
    // A curve that is steep from the start, which the game has in 256 rows: a row is ten metres here, there is nothing in the first half of one and all after one and a half.
    own::Effects steep = e;
    steep.fog.start = 0;
    steep.fog.end = 2560;
    steep.fog.curve.assign(256, {1, 1, 1});
    steep.fog.curve[0] = {0, 0, 0};
    const std::vector<uint8_t> first = w.show(steep, 4.5f, 3), first_clear = w.show(clear, 4.5f, 3), second = w.show(steep, 10, 5), third = w.show(steep, 20, 10);
    REQUIRE(!first.empty() && !first_clear.empty() && !second.empty() && !third.empty());
    CHECK(near(at(first, 64, 48)[0], at(first_clear, 64, 48)[0]));
    CHECK(at(second, 64, 48)[0] < at(first, 64, 48)[0] - 10 && at(second, 64, 48)[0] > 20);
    CHECK(at(third, 64, 48)[0] < 3);
}

// A fog whose colour is given as it is shown looks the same under any exposure. While the eye is on its way it has the brightness for the end of it.
NXTEST(fog_as_shown) {
    Rig r;
    REQUIRE(r.make());
    auto noon = std::make_shared<own::Light>(), dusk = std::make_shared<own::Light>();
    *noon = {{0.6f, 0.8f, 0}, {2000, 2000, 2000}, {400, 400, 400}, {9, 9, 9}};
    *dusk = {{0.6f, 0.8f, 0}, {200, 200, 200}, {40, 40, 40}, {9, 9, 9}};
    const float m[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0.1f, 0, 0, -1, 0};
    std::copy(std::begin(m), std::end(m), r.uniforms.clip);
    const Image depth = r.paint(flat(0.002f)), bright = r.paint(flat(1600)), dark = r.paint(flat(100));   // 50 m away
    REQUIRE(depth && bright && dark);
    r.depth = depth.view;
    r.light = noon;
    enum { kFar, kLow, kBox, kFogs };
    const auto with = [](own::Effects e, int which, float level) {
        const own::Ramp color = {{level, level, level}, {level, level, level}};
        if (which == kLow) {
            e.height_fog.ramp = color;
            e.height_fog.as_shown = true;
            e.height_fog.curve.fill(1);
            e.height_fog.end = 1;
            return e;
        }
        e.fog.end = 1;
        e.fog.ramp = color;
        e.fog.as_shown = which == kFar;
        if (which == kBox) {
            e.fog.ramp = {{9999, 0, 0}, {9999, 0, 0}};
            e.fog.box = {true, {0, 0, 0}, {900, 900, 900}, {1, 1, 1}, 0, 1, 1, {level, level, level}, true};
        }
        return e;
    };
    own::Effects fixed = plain_exposure(), by_light, by_picture;
    by_light.bloom.strength = by_picture.bloom.strength = 0;
    by_light.exposure.by_light = true;
    by_light.exposure.brighter_speed = by_light.exposure.darker_speed = by_picture.exposure.brighter_speed = by_picture.exposure.darker_speed = 1e6f;
    const auto seen = [&](const own::Effects& e, const Image& scene) {
        const std::vector<uint8_t> px = r.show(scene, &e, {}, false, 3);
        return px.empty() ? -1 : static_cast<int>(at(px, 64, 48)[1]);
    };
    const auto is = [&](int got, float light, const char* how, int which) {
        const float want = srgb(curve(light, fixed.tone, fixed.tone.white) / fixed.tone.white);
        if (!near(got, want, 3)) std::printf("      %s, fog %d: %d, not %.0f\n", how, which, got, want);
        return near(got, want, 3);
    };
    constexpr float kLevel = 0.1f, kShown = 1.44f * kLevel;
    for (int which = 0; which < kFogs; ++which) {
        for (const float exposure : {0.0002f, 0.001f, 0.02f}) {
            fixed.exposure.fixed = exposure;
            CHECK(is(seen(with(fixed, which, kLevel), bright), kShown, "fixed", which));
        }
        for (const auto& light : {noon, dusk}) {
            r.light = light;
            CHECK(is(seen(with(by_light, which, kLevel), bright), kShown, "by the light", which));
        }
        r.light = noon;
        for (const Image* scene : {&bright, &dark})
            for (const float contrast : {1.0f, 0.5f}) {          // in the last step, and in the early one
                own::Effects e = with(by_picture, which, kLevel);
                e.exposure.bright_contrast = contrast;
                CHECK(is(seen(e, *scene), kShown, contrast < 1 ? "by the picture, early" : "by the picture", which));
            }
        // The eye stays where it was, and the fog is as bright as it will look at the end.
        own::Effects e = with(by_light, which, 10 * kLevel);
        seen(e, bright);
        e.exposure.brighter_speed = e.exposure.darker_speed = 0;
        r.light = dusk;
        CHECK(is(seen(e, bright), kShown, "on the way, by the light", which));
        r.light = noon;
        e = with(by_picture, which, 16 * kLevel);
        seen(e, bright);
        e.exposure.brighter_speed = e.exposure.darker_speed = 0;
        CHECK(is(seen(e, dark), kShown, "on the way, by the picture", which));
    }
}

// The measured brightness is copied into the numbers of the last step only where that step lays such a fog itself.
PFN_vkCmdCopyBuffer g_copy_buffer = nullptr;
int g_one_number = 0;
VKAPI_ATTR void VKAPI_CALL count_one_number(VkCommandBuffer cb, VkBuffer from, VkBuffer to, uint32_t n, const VkBufferCopy* c) {
    g_one_number += n == 1 && c->size == sizeof(float);
    g_copy_buffer(cb, from, to, n, c);
}
NXTEST(fog_as_shown_is_copied_where_it_is_read) {
    Rig r;
    REQUIRE(r.make());
    const float m[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0.1f, 0, 0, -1, 0};
    std::copy(std::begin(m), std::end(m), r.uniforms.clip);
    const Image depth = r.paint(flat(0.002f)), scene = r.paint(flat(1600));
    REQUIRE(depth && scene);
    own::Effects e;                               // the exposure comes from the picture
    e.bloom.strength = 0;
    e.fog.end = 1;
    e.fog.ramp = {{0.1f, 0.1f, 0.1f}, {0.1f, 0.1f, 0.1f}};
    e.fog.as_shown = true;
    int copies[2];
    for (const bool laid : {false, true}) {       // laid: an earlier step had the fog, so the last one gets no depth
        r.depth = laid ? VK_NULL_HANDLE : depth.view;
        REQUIRE(!r.show(scene, &e, {}, false, 3).empty());
        g_one_number = 0;
        g_copy_buffer = std::exchange(vkCmdCopyBuffer, count_one_number);
        const bool drawn = !r.show(scene, &e, {}, false, 1).empty();
        vkCmdCopyBuffer = g_copy_buffer;
        REQUIRE(drawn);
        copies[laid] = g_one_number;
    }
    std::printf("      %d copies where the last step lays the fog, %d where it is there\n", copies[0], copies[1]);
    CHECK_EQ(copies[0] - copies[1], 1);
}

// Air of its own inside a box, in place of the fog around it.
NXTEST(fog_in_a_box) {
    Rig r;
    REQUIRE(r.make());
    World w(r);
    REQUIRE(w.ok);
    own::Effects clear = plain_exposure();
    clear.sky.ramp = {{500, 500, 500}, {500, 500, 500}};
    own::Effects e = clear;
    e.fog.ramp = {{100, 100, 100}, {100, 100, 100}};
    e.fog.start = 0;
    e.fog.end = 1;
    own::Fog::Box& b = e.fog.box;
    b.on = true;
    b.middle[0] = 12;                             // from 7 to 17 it is whole, and there is none from 2 and 22 on
    b.middle[2] = -20;
    b.half[0] = b.margin[0] = 5;
    b.half[1] = b.half[2] = 1000;
    b.start = 0;
    b.end = 1;
    for (float& v : b.color) v = 400;
    const std::vector<uint8_t> none = w.show(clear, 20, 30), whole = w.show(e, 20, 30);   // a wall 20 m away that fills the picture
    b.start = 5;                                  // and one that is not complete at the wall, with nothing outside
    b.end = 65;
    b.power = 0.5f;
    e.fog.start = 1000;
    e.fog.end = 2000;
    const std::vector<uint8_t> part = w.show(e, 20, 30);
    REQUIRE(!none.empty() && !whole.empty() && !part.empty());
    bool half = false;
    for (uint32_t x = 2; x < kW; x += 5) {
        const uint32_t y = kH / 2;
        const float side = 20 * ((static_cast<float>(x) + 0.5f) / (kW / 2) - 1), up = 20 * (1 - (static_cast<float>(y) + 0.5f) / (kH / 2));
        const float inside = 1 - std::clamp((std::abs(side - 12) - 5) / 5, 0.0f, 1.0f);
        half |= inside > 0.2f && inside < 0.8f;
        CHECK(near(at(whole, x, y)[1], shown(100 + inside * 300, e), 2));
        float low = 0, high = 4;                  // the wall's light: what is shown as it is
        for (int i = 0; i < 40; ++i) (shown_light(0.5f * (low + high), clear) < static_cast<float>(at(none, x, y)[1]) ? low : high) = 0.5f * (low + high);
        const float share = inside * std::sqrt(std::clamp((std::sqrt(side * side + up * up + 400) - 5) / 60, 0.0f, 1.0f));
        CHECK(near(at(part, x, y)[1], shown_light(low + share * (400 / kUnit - low), e), 2));
    }
    CHECK(half);
}

// The light around the sun, and the moon.
NXTEST(glow_and_moon) {
    Rig r;
    REQUIRE(r.make());
    World w(r);
    REQUIRE(w.ok);
    own::Effects e = plain_exposure();
    e.sky.ramp = {{200, 200, 200}, {200, 200, 200}};
    const std::vector<uint8_t> none = w.show(e, 10, 1);
    REQUIRE(!none.empty());
    // A map with 64 on the side that lies towards -z, which is where the camera looks.
    const auto map = [](float red, float blue) {
        auto g = std::make_shared<own::SkyGlow>();
        const auto exponent = [](float v) { return v > 0 ? static_cast<uint32_t>(std::log2(v)) + 15 : 0u; };
        g->texels.assign(own::SkyGlow::kSize * own::SkyGlow::kSize * 6, 0);
        std::fill_n(g->texels.begin() + own::SkyGlow::kSize * own::SkyGlow::kSize * 4, own::SkyGlow::kSize * own::SkyGlow::kSize, exponent(red) << 6 | exponent(blue) << 27);
        return g;
    };
    own::Effects glow = e;
    glow.sky.glow[0] = map(64, 0);
    glow.sky.glow_gain[0] = 2;
    glow.sky.glow_stops[1] = 1;               // twice as bright high up
    glow.sky.glow_height[0] = 0.4f;
    glow.sky.glow_height[1] = 0.45f;
    const std::vector<uint8_t> one = w.show(glow, 10, 1);
    REQUIRE(!one.empty());
    CHECK(at(one, 30, 48)[0] > at(none, 30, 48)[0] + 20);
    CHECK(at(one, 64, 8)[0] > at(one, 64, 40)[0] + 10 && at(one, 64, 90)[0] == at(one, 64, 60)[0]);
    own::Effects pale = glow;                 // the sky and the glow lose their colour together
    pale.sky.ramp = in_scene(own::Ramp{{200, 100, 100}, {200, 100, 100}});
    pale.sky.saturation = 0;
    const std::vector<uint8_t> p = w.show(pale, 10, 1);
    REQUIRE(!p.empty());
    const auto both = in_scene({200 + 128, 100, 100});   // no saturation is the largest value in the space the scene is in
    for (int k = 0; k < 3; ++k) CHECK(near(at(p, 64, 90)[k], shown(std::max({both[0], both[1], both[2]}), e), 3));
    glow.sky.glow[1] = map(0, 64);            // another one, and the first one changed for a third
    glow.sky.glow_gain[1] = 2;
    glow.sky.glow[0] = map(0, 0);
    const std::vector<uint8_t> two = w.show(glow, 10, 1);
    REQUIRE(!two.empty());
    CHECK(at(two, 30, 48)[2] > at(none, 30, 48)[2] + 20 && at(two, 30, 48)[0] < at(one, 30, 48)[0] - 20);
    glow.sky.glow_gain[0] = glow.sky.glow_gain[1] = 0;
    w.own.discard();                          // what was recorded is lost, and the next picture has no use for the maps
    CHECK(w.show(glow, 10, 1) == none);
    glow.sky.glow_gain[0] = glow.sky.glow_gain[1] = 2;
    CHECK(w.show(glow, 10, 1) == two);

    // The moon ahead and above, with a picture whose left half is dark.
    static VkImageView picture;
    picture = r.paint([](uint32_t x, uint32_t) { return x < 32 ? Rgb{0, 0, 0} : Rgb{1, 1, 1}; }, 64, 64).view;
    w.texture = [](uint64_t handle) { return handle == 9 ? own::Picture{picture, VK_NULL_HANDLE, 1} : own::Picture{}; };
    own::Effects night = e;
    own::Moon& m = night.sky.moon;
    m.map = 9;
    m.size = 0.2f;
    const float direction[3] = {0, 0.5f, -1}, length = std::sqrt(1.25f);
    for (int i = 0; i < 3; ++i) {
        m.direction[i] = direction[i] / length;
        m.light_direction[i] = -direction[i] / length;   // full moon
        m.color[i] = 800;
    }
    const std::vector<uint8_t> full = w.show(night, 10, 1);
    REQUIRE(!full.empty());
    CHECK(near(at(full, 66, 24)[1], shown(1000, e), 6) && at(full, 60, 24)[1] == at(none, 60, 24)[1]);
    CHECK(at(full, 64, 4)[1] == at(none, 64, 4)[1] && at(full, 90, 24)[1] == at(none, 90, 24)[1] && at(full, 64, 90)[1] == at(none, 64, 90)[1]);
    own::Effects dark = night, missing = night, halo = night;
    for (int i = 0; i < 3; ++i) dark.sky.moon.light_direction[i] = m.direction[i];   // new moon
    missing.sky.moon.map = 8;
    halo.sky.moon.halo.fill(1);
    halo.sky.moon.halo_cosine = std::cos(0.5f);
    for (float& v : halo.sky.moon.halo_color) v = 300;
    CHECK(w.show(dark, 10, 1) == none);
    CHECK(w.show(missing, 10, 1) == none);
    const std::vector<uint8_t> h = w.show(halo, 10, 1);
    REQUIRE(!h.empty());

    CHECK(near(at(h, 60, 24)[1], shown(500, e), 3) && near(at(h, 84, 24)[1], shown(500, e), 3) && at(h, 64, 90)[1] == at(none, 64, 90)[1]);
    // A grain of a tenth: every pixel its own, not above it, and none beyond the halo.
    halo.sky.moon.halo_grain = 0.1f;
    const std::vector<uint8_t> grained = w.show(halo, 10, 1);
    REQUIRE(!grained.empty());
    int least = 255, most = 0;
    float sum = 0;
    for (int x = 0; x < 6; ++x)
        for (int y = 0; y < 4; ++y) {
            const int v = at(grained, 56 + x, 22 + y)[1];
            least = std::min(least, v);
            most = std::max(most, v);
            sum += static_cast<float>(v) / 24;
        }
    CHECK(static_cast<float>(least) >= shown(470, e) - 3 && static_cast<float>(most) <= shown(530, e) + 3 && most > least + 2);
    CHECK(near(static_cast<int>(sum), shown(500, e), 4));
    CHECK(at(grained, 64, 90)[1] == at(none, 64, 90)[1]);

    // A narrow view of just the halo, about 1/65536 radian per pixel. Neighbours should
    // differ as much as two independent samples, even here.
    const float narrow[16] = {1024, 0, 0, 0, 0, 4096.0f / 3, 0, 0, 0, 0, 0, 0.1f, 0, 0, -1, 0};
    w.camera = narrow;
    w.solid = false;
    halo.sky.moon.size = 0;
    halo.sky.moon.direction[1] = 0;
    halo.sky.moon.direction[2] = -1;
    const auto fine = w.show(halo, 10, 1);
    REQUIRE(!fine.empty());
    double mean = 0, square = 0, differences = 0;
    for (uint32_t y = 1; y < kH; ++y)
        for (uint32_t x = 1; x < kW; ++x) {
            const double value = at(fine, x, y)[1];
            const double dx = value - at(fine, x - 1, y)[1], dy = value - at(fine, x, y - 1)[1];
            mean += value;
            square += value * value;
            differences += dx * dx + dy * dy;
        }
    constexpr int count = (kW - 1) * (kH - 1);
    mean /= count;
    const double variance = square / count - mean * mean;
    REQUIRE(variance > 0);
    // Uniform grain within the range already checked above has variance width squared over twelve.
    const double width = shown(530, e) - shown(470, e);
    std::printf("    halo mean %.3f, variance %.3f (expected %.3f), neighbour ratio %.3f\n", mean, variance, width * width / 12, differences / (4 * count * variance));
    CHECK(std::abs(mean - shown(500, e)) < 2);
    CHECK(std::abs(variance - width * width / 12) < width * width / 48);
    CHECK(std::abs(differences / (4 * count) - variance) < variance * 0.1);
}

// Fog of one colour, fog that starts elsewhere, and fog by height.
NXTEST(fog_kinds) {
    Rig r;
    REQUIRE(r.make());
    World w(r);
    REQUIRE(w.ok);
    own::Effects clear = plain_exposure();
    clear.sky.ramp = {{500, 500, 500}, {500, 500, 500}};
    own::Effects e = clear;
    e.fog.ramp = in_scene(own::Ramp{{0, 0, 360}, {0, 0, 360}});
    const float exposed = shown(360, e);
    e.fog.start = 10;
    e.fog.end = 110;
    own::Effects darker = e;
    darker.exposure.fixed = 0.25f;
    const std::vector<uint8_t> all = w.show(e, 200, 150), again = w.show(darker, 200, 150);
    REQUIRE(!all.empty() && !again.empty());
    CHECK(at(all, 64, 48)[0] < 3 && near(at(all, 64, 48)[2], exposed, 3) && near(at(again, 64, 48)[2], shown(90, e), 3));
    own::Effects away = e;                    // around the wall's middle
    away.fog.has_origin = true;
    away.fog.origin[1] = 2;
    away.fog.origin[2] = -200;
    const std::vector<uint8_t> a = w.show(away, 200, 150), none = w.show(clear, 200, 150);
    REQUIRE(!a.empty() && !none.empty());
    CHECK(std::equal(at(a, 64, 48), at(a, 64, 48) + 3, at(none, 64, 48)) && at(a, 100, 48)[0] < at(none, 100, 48)[0] - 10);

    own::Effects low = clear;                 // complete at -20, none above 10. The camera is at 2, and the wall from -38 to 42
    own::HeightFog& g = low.height_fog;
    g.ramp = in_scene(own::Ramp{{0, 0, 480}, {0, 0, 480}});
    g.full = -20;
    g.none = 10;
    g.end = 1;
    for (size_t i = 0; i < g.curve.size(); ++i) g.curve[i] = static_cast<float>(i) / static_cast<float>(g.curve.size() - 1);
    const std::vector<uint8_t> l = w.show(low, 60, 40), plain = w.show(clear, 60, 40);
    REQUIRE(!l.empty() && !plain.empty());
    CHECK(std::equal(at(l, 64, 30), at(l, 64, 30) + 3, at(plain, 64, 30)) && at(l, 64, 2)[0] == at(plain, 64, 2)[0]);
    CHECK(at(l, 64, 48)[0] < at(plain, 64, 48)[0] - 8 && at(l, 64, 48)[0] > at(l, 64, 60)[0] + 8);
    CHECK(at(l, 64, 74)[0] < 3 && near(at(l, 64, 74)[2], shown(480, e), 3));
    CHECK(at(l, 64, 94)[0] == at(plain, 64, 94)[0]);   // the sky has none
    own::Effects begun = low;                // less than half a step of the curve's 256: nothing, however bright the fog is
    begun.height_fog.ramp = in_scene(own::Ramp{{0, 0, 48000}, {0, 0, 48000}});
    begun.height_fog.full = -40000;          // .0006 of the way. Of the fog that is 29, if it counted
    const std::vector<uint8_t> n = w.show(begun, 60, 40);
    begun.height_fog.full = -9800;           // .0025: a little more than half a step
    const std::vector<uint8_t> more = w.show(begun, 60, 40);
    REQUIRE(!n.empty() && !more.empty());
    CHECK(std::equal(at(n, 64, 60), at(n, 64, 60) + 3, at(plain, 64, 60)));
    CHECK(at(more, 64, 60)[2] > at(plain, 64, 60)[2] + 3);
    own::Effects sky = low, half = low, later = low, both = low;
    sky.height_fog.over_sky = true;
    half.height_fog.most = 0.5f;
    later.height_fog.start = 500;
    later.height_fog.end = 600;
    both.fog = e.fog;
    const std::vector<uint8_t> s = w.show(sky, 60, 40), t = w.show(half, 60, 40), u = w.show(later, 60, 40), v = w.show(both, 200, 150);
    REQUIRE(!s.empty() && !t.empty() && !u.empty() && !v.empty());
    CHECK(at(s, 64, 94)[0] < 3 && at(s, 64, 2)[0] == at(plain, 64, 2)[0]);
    sky.height_fog.full = -40000;             // the sky is 20 km away, not at the end of the world: this fog is not complete there
    sky.height_fog.none = 0;
    const std::vector<uint8_t> deep = w.show(sky, 60, 40);
    REQUIRE(!deep.empty());
    CHECK(at(deep, 64, 94)[0] > at(s, 64, 94)[0] + 5 && at(deep, 64, 94)[0] < at(plain, 64, 94)[0]);
    CHECK(at(t, 64, 74)[0] > 30 && at(t, 64, 74)[0] < at(plain, 64, 74)[0] - 10);
    CHECK(u == plain);
    own::Effects high = low;                  // complete at 24, none below -6: the other way round
    high.height_fog.full = 24;
    high.height_fog.none = -6;
    const std::vector<uint8_t> x = w.show(high, 60, 40);
    REQUIRE(!x.empty());
    CHECK(at(x, 64, 22)[0] < 3 && std::equal(at(x, 64, 64), at(x, 64, 64) + 3, at(plain, 64, 64)) && at(x, 64, 48)[0] < at(plain, 64, 48)[0] - 8);
    CHECK(near(at(v, 64, 74)[2], shown(480, e), 3) && near(at(v, 64, 30)[2], exposed, 3));
    high.height_fog.full = 2.0005f;           // nearly no height between the two: a border, with the fog above it
    high.height_fog.none = 2;
    const std::vector<uint8_t> thin = w.show(high, 60, 40);
    REQUIRE(!thin.empty());
    CHECK(at(thin, 64, 30)[0] < 3 && std::equal(at(thin, 64, 64), at(thin, 64, 64) + 3, at(plain, 64, 64)));
}

// The saturation of a fog's own colours is multiplied with the extra one, and only the product ends at a pure colour: here three times and a half.
NXTEST(fog_with_two_saturations) {
    Rig r;
    REQUIRE(r.make());
    World w(r);
    REQUIRE(w.ok);
    own::Effects far = plain_exposure(), low = far;
    far.tone.wide = false;
    low.tone.wide = false;
    far.fog.ramp = {{200, 300, 360}, {200, 300, 360}};
    far.fog.start = -2;                       // complete everywhere, with all of the extra one
    far.fog.end = -1;
    far.fog.own_saturation = 3;
    far.fog.extra_saturation = -0.5f;
    own::HeightFog& g = low.height_fog;
    g.ramp = far.fog.ramp;
    g.full = 1000;
    g.none = 1001;
    g.start = -2;
    g.end = -1;
    g.own_saturation = 3;
    g.extra_saturation = -0.5f;
    g.curve.fill(1);
    for (const own::Effects& e : {far, low}) {
        const std::vector<uint8_t> px = w.show(e, 200, 150);
        REQUIRE(!px.empty());
        for (int i = 0; i < 3; ++i) CHECK(near(at(px, 64, 48)[i], shown(std::array{120.0f, 270.0f, 360.0f}[i], e), 3));
    }
}

// The nearly black fog of a cave loses most of its colour, with factors of 1 for the saturation too: the game's way to HSV and back does that to it.
NXTEST(fog_of_a_dark_cave) {
    Rig r;
    REQUIRE(r.make());
    World w(r);
    REQUIRE(w.ok);
    w.light = std::make_shared<own::Light>();
    own::Effects e = plain_exposure();
    e.tone.wide = false;
    e.exposure.fixed = 2e6f / 2300;           // the fog is then as bright as 200 with our stand-in light
    e.fog.ramp = {{1e-4f, 5e-5f, 0}, {1e-4f, 5e-5f, 0}};
    e.fog.start = -2;                         // complete everywhere
    e.fog.end = -1;
    const std::vector<uint8_t> px = w.show(e, 200, 150);
    REQUIRE(!px.empty());
    // The largest channel is t, d more than the smallest, and the middle one m more: the saturation is d / (t + 0.0001) after it, and the middle one has
    // 6 m / (6 d + 0.0001) of the way from the smallest to the largest.
    for (int i = 0; i < 3; ++i) CHECK(near(at(px, 64, 48)[i], shown(std::array{200.0f, 142.9f, 100.0f}[i], e), 4));   // a trace of the wall shows at this exposure

    // An eye that sees so little takes colour out of what is behind the fog too, and that needs a second picture of the scene. Only fog by distance does
    // it, and the picture goes when nothing has needed it for a while.
    e.exposure.fixed *= 40;
    e.soft_glow.amount = 1e-6f;                   // too little to be seen, but it needs the fog's step before the last one
    for (auto& color : e.fog.ramp) color = {2.5e-6f, 2.5e-6f, 2.5e-6f};
    static int asked;
    static bool refuse;
    struct Watch {
        Watch() {
            asked = 0;
            refuse = false;
            allocation_result_for_test = [](const char* name) {
                if (std::string_view(name) != "own fogged scene") return VK_SUCCESS;
                ++asked;
                return refuse ? VK_ERROR_OUT_OF_DEVICE_MEMORY : VK_SUCCESS;
            };
        }
        ~Watch() { allocation_result_for_test = nullptr; }
    } watch;
    const auto asks = [&](const own::Effects& effects) {
        asked = 0;
        const bool shown = !w.show(effects, 200, 150).empty();
        return shown ? asked : -1;
    };
    own::Effects none = e, low = e, bright = e;
    none.fog = {};
    low.fog = {};
    low.height_fog.ramp = e.fog.ramp;
    low.height_fog.full = 100;
    low.height_fog.none = 200;
    low.height_fog.end = 1;
    low.height_fog.curve.fill(1.0f);
    bright.exposure.fixed = 1;
    CHECK_EQ(asks(low), 0);
    CHECK_EQ(asks(bright), 0);
    CHECK_EQ(asks(e), 1);
    CHECK_EQ(asks(e), 0);                         // it is there
    const std::vector<uint8_t> grey = w.show(e, 200, 150);
    REQUIRE(!grey.empty());
    w.frames = 620;
    CHECK_EQ(asks(none), 0);
    w.frames = 5;
    CHECK_EQ(asks(e), 1);                         // it had gone
    w.frames = 620;
    CHECK_EQ(asks(none), 0);
    w.frames = 5;
    refuse = true;                                // no memory: the fog is blended onto the scene, which gives the same but for colour
    asked = 0;
    const std::vector<uint8_t> blended = w.show(e, 200, 150);
    REQUIRE(!blended.empty());
    CHECK_EQ(asked, 1);
    CHECK(at(grey, 64, 48)[1] > 30 && near(at(blended, 64, 48)[1], at(grey, 64, 48)[1], 2) && near(at(blended, 4, 4)[1], at(grey, 4, 4)[1], 2));
    refuse = false;
    w.frames = 620;                               // until it is tried again
    CHECK_EQ(asks(none), 0);
    // The exposure that the light at a spot gives, which the last frames tell.
    w.frames = 12;
    own::Effects spot = e;
    spot.exposure = {};
    spot.exposure.by_light = spot.exposure.spot = true;
    spot.exposure.bias = 0;
    CHECK_EQ(asks(spot), 0);
    spot.exposure.bias = -24;                     // the eye thinks it is as dark as that
    CHECK_EQ(asks(spot), 1);
}

// Hot air moves the edges of far things, more in the middle than at the sides, and nothing that is near.
NXTEST(hot_air) {
    Rig r;
    REQUIRE(r.make());
    World w(r);
    REQUIRE(w.ok);
    own::Effects e = plain_exposure(), hot;
    e.sky.ramp = in_scene(own::Ramp{{500, 0, 0}, {500, 0, 0}});
    hot = e;
    hot.haze.amount = 0.1f;
    hot.haze.start = 5;
    hot.haze.range = 10;
    const std::vector<uint8_t> plain = w.show(e, 200, 100), moved = w.show(hot, 200, 100), again = w.show(hot, 200, 100);
    REQUIRE(!plain.empty() && !moved.empty());
    int changed = 0;
    for (uint32_t y = 0; y < kH; ++y) {
        for (uint32_t x = 0; x < kW; ++x) changed += at(plain, x, y)[1] != at(moved, x, y)[1];
        CHECK(at(plain, 0, y)[1] == at(moved, 0, y)[1] && at(plain, kW - 1, y)[1] == at(moved, kW - 1, y)[1]);
    }
    CHECK(changed > 50);
    CHECK(moved == again);                    // it moves with the game's clock only
    hot.haze.start = 1000;                    // the wall is nearer: it does not move, and the sky takes nothing from it
    const std::vector<uint8_t> still = w.show(hot, 200, 100);
    REQUIRE(!still.empty());
    // The sky moves up to the wall, and nothing of the wall gets into it.
    const int wall = at(plain, 64, 48)[1], air = at(plain, 64, 4)[1];
    CHECK(wall > 20 && air < wall);
    for (uint32_t i = 0; i < kW * kH; ++i) CHECK(still[i * 4 + 1] == plain[i * 4 + 1] && (plain[i * 4 + 1] == wall || plain[i * 4 + 1] == air));
    hot.haze.start = 5;
    hot.fog.ramp = in_scene(own::Ramp{{0, 0, 480}, {0, 0, 480}});
    hot.fog.start = 10;
    hot.fog.end = 400;
    CHECK(!w.show(hot, 200, 100, false, true).empty());   // with fog, the other way up and in the split view
}

// A bright sky behind thick fog, and a dark wall before it: along the wall's edge, which hot air moves, the sky's light comes through nowhere and nothing is a mix of the two.
NXTEST(hot_air_and_fog) {
    Rig r;
    REQUIRE(r.make());
    World w(r);
    REQUIRE(w.ok);
    own::Effects e = plain_exposure();
    e.sky.ramp = in_scene(own::Ramp{{20000, 20000, 20000}, {20000, 20000, 20000}});
    own::HeightFog& f = e.height_fog;
    f.ramp = in_scene(own::Ramp{{0, 0, 60}, {0, 0, 60}});
    f.over_sky = true;
    f.full = 1000;
    f.none = 2000;
    f.start = 50;
    f.end = 60;
    for (size_t i = 0; i < f.curve.size(); ++i) f.curve[i] = 1;
    own::Effects hot = e;
    hot.haze.amount = 0.1f;
    hot.haze.start = 5;
    hot.haze.range = 10;
    const std::vector<uint8_t> plain = w.show(e, 20, 10), moved = w.show(hot, 20, 10);
    REQUIRE(!plain.empty() && !moved.empty());
    const uint8_t *wall = at(plain, 64, 48), *sky = at(plain, 64, 4);
    CHECK(wall[0] > sky[0] + 20 && wall[0] < 220 && sky[2] > sky[0] + 20);
    const auto is = [](const uint8_t* a, const uint8_t* b) { return near(a[0], b[0], 2) && near(a[1], b[1], 2) && near(a[2], b[2], 2); };
    int changed = 0, mixed = 0;
    for (uint32_t i = 0; i < kW * kH; ++i) {
        changed += plain[i * 4] != moved[i * 4];
        mixed += !is(&moved[i * 4], wall) && !is(&moved[i * 4], sky);     // each point is one of the two
    }
    CHECK(changed > 50);
    CHECK_EQ(mixed, 0);
}

// Colour that flows in from one side, and edges that get darker, against the same rule worked out here.
NXTEST(colour_from_one_side_and_dark_edges) {
    Rig r;
    REQUIRE(r.make());
    own::Effects e = plain_exposure();
    e.tone.wide = false;
    const Image grey = r.paint([](uint32_t, uint32_t) { return Rgb{0.2f, 0.2f, 0.2f}; });
    REQUIRE(grey);
    own::Wash& w = e.wash;
    w.amount = 0.8f;
    w.color[0] = 0.02f, w.color[1] = 0.1f, w.color[2] = 0.6f;
    w.angle = 0.5f;
    w.middle[0] = 0.45f, w.middle[1] = 0.6f;
    w.reach = 0.86f;
    own::Edges& g = e.edges;
    g.on = true;
    g.color[0] = 0.3f;
    g.middle[1] = 0.4f;
    g.end = 0.4f, g.width = 0.3f, g.power = 1.5f, g.round = 0.4f;
    const float exposed = 0.2f * e.exposure.fixed;
    const auto expected = [&](int x, int y) {
        const float u = (x + 0.5f) / kW, v = (y + 0.5f) / kH;
        const float dx = (0.5f - u) * (1 + (static_cast<float>(kW) / kH - 1) * 0.4f), k = std::pow(std::clamp((0.4f - std::hypot(dx, 0.4f - v) * 0.707f) / 0.3f, 0.0f, 1.0f), 1.5f);
        const float a = u - 0.45f, b = 0.6f - v, px = a * std::cos(0.5f) - b * std::sin(0.5f), py = a * std::sin(0.5f) + b * std::cos(0.5f), size = std::hypot(px, py);
        const float side = 1 - std::acos(std::abs(px) / size) * 2 / 3.14159265f, away = 1 - (1 - side * side) * std::clamp(2 * py, 0.0f, 1.0f);
        const float part = 0.8f * (1 - std::pow(std::clamp(1 - size * size * 0.86f * 0.86f, 0.0f, 1.0f), 0.2f)) * (1 - away * away);
        std::array<float, 3> c;
        for (int i = 0; i < 3; ++i) c[i] = srgb(curve(exposed * (g.color[i] + (1 - g.color[i]) * k) + w.color[i] * part, e.tone, e.tone.white) / e.tone.white);
        return c;
    };
    const std::vector<uint8_t> px = r.show(grey, &e);
    REQUIRE(!px.empty());
    for (const auto& [x, y] : {std::pair{64, 38}, {64, 4}, {10, 10}, {118, 20}, {30, 50}, {90, 90}, {5, 90}})
        for (int i = 0; i < 3; ++i) CHECK(near(at(px, x, y)[i], expected(x, y)[i], 2));
    CHECK(at(px, 64, 4)[2] > at(px, 64, 90)[2] + 20);
    // At its very start it has no softness and is not there, however strong it is. Where its reach has ended it is all there.
    own::Effects start = e, no_wash = e;
    no_wash.wash.amount = 0;
    start.wash.amount = 1000;
    start.wash.softness = 0;
    const std::vector<uint8_t> without = r.show(grey, &no_wash);
    CHECK(!without.empty() && r.show(grey, &start) == without);
    start.wash.reach = 5;
    const std::vector<uint8_t> ended = r.show(grey, &start);
    CHECK(!ended.empty() && at(ended, 64, 4)[2] == 255);
}

// Fog that takes its colours from the light around the place. In front of the camera, which looks along -z, is the cube's face +z.
NXTEST(fog_in_the_colours_of_its_place) {
    Rig r;
    REQUIRE(r.make());
    World w(r);
    REQUIRE(w.ok);
    Image cube;
    ImageDesc id;
    id.format = VK_FORMAT_R16G16B16A16_SFLOAT;
    id.flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    id.array_layers = 6;
    id.width = id.height = 16;                // away from the borders to other faces
    REQUIRE(r.dev->create_image(id, &cube) == VK_SUCCESS);
    constexpr float kBlue[3] = {0.0433131f, 0.0113623f, 0.8955953f};      // BT.709's blue in BT.2020
    REQUIRE(r.dev->submit_once([&](VkCommandBuffer cb) {
        own::image_barrier(cb, cube.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           0, 0, VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, 6);
        for (uint32_t face = 0; face < 6; ++face) {
            const VkClearColorValue color = face == 4 ? VkClearColorValue{{360 * kBlue[0], 360 * kBlue[1], 360 * kBlue[2], 1}} : VkClearColorValue{{900, 0, 0, 1}};
            const VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, face, 1};
            vkCmdClearColorImage(cb, cube.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &color, 1, &range);
        }
        own::image_barrier(cb, cube.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                           VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                           VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, 6);
    }));
    g_place = cube.view;
    own::Effects clear = plain_exposure();
    clear.exposure.fixed = 0.001f;
    clear.tone.wide = true;                                              // the cube is in the space the picture is made in
    auto light = std::make_shared<own::Light>();
    light->irradiance = 7;
    w.light = light;
    for (const bool by_height : {false, true}) {
        own::Effects ramp = clear;
        (by_height ? ramp.height_fog.ramp : ramp.fog.ramp) = in_scene(own::Ramp{{0, 0, 360}, {0, 0, 360}});
        ramp.fog.start = 10;
        ramp.fog.end = 110;
        ramp.height_fog.full = 100;
        ramp.height_fog.none = 200;
        ramp.height_fog.end = 1;
        ramp.height_fog.curve.fill(1.0f);
        own::Effects place = ramp;
        (by_height ? place.height_fog.ramp : place.fog.ramp).clear();
        (by_height ? place.height_fog.of_place : place.fog.of_place) = true;
        const std::vector<uint8_t> a = w.show(ramp, 200, 150), b = w.show(place, 200, 150), none = w.show(clear, 200, 150);
        REQUIRE(!a.empty() && !b.empty() && !none.empty());
        for (int i = 0; i < 3; ++i) CHECK(near(at(a, 64, 48)[i], at(b, 64, 48)[i], 2));
        CHECK(at(b, 64, 48)[2] > at(none, 64, 48)[2] + 20 || at(b, 64, 48)[0] + 20 < at(none, 64, 48)[0]);
        auto dark = std::make_shared<own::Light>(*light);                // without the cube there is no such fog
        dark->irradiance = 8;
        w.light = dark;
        const std::vector<uint8_t> missing = w.show(place, 200, 150), without = w.show(clear, 200, 150);
        CHECK(!missing.empty() && missing == without);
        w.light = light;
        for (own::Effects* e : {&place, &ramp}) (by_height ? e->height_fog.own_saturation : e->fog.own_saturation) = 0;   // grey as bright as its strongest channel
        const std::vector<uint8_t> grey = w.show(place, 200, 150), same = w.show(ramp, 200, 150);
        REQUIRE(!grey.empty());
        CHECK(near(at(grey, 64, 48)[0], at(grey, 64, 48)[2], 2) && at(grey, 64, 48)[0] > at(b, 64, 48)[0] + 20);
        REQUIRE(!same.empty());
        for (int i = 0; i < 3; ++i) CHECK(near(at(same, 64, 48)[i], at(grey, 64, 48)[i], 2));
    }
    r.dev->wait_idle();
    g_place = VK_NULL_HANDLE;
    r.dev->destroy_image(cube);
}

// shaders/fog.glsl for things that are drawn after the fog: at each point of a picture the same colour as from the last step.
NXTEST(fog_for_things_drawn_after_it) {
    Rig r;
    REQUIRE(r.make());
    const VkDevice d = r.dev->device();
    Image cube;
    ImageDesc id;
    id.format = VK_FORMAT_R16G16B16A16_SFLOAT;
    id.flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    id.array_layers = 6;
    id.width = id.height = 4;
    REQUIRE(r.dev->create_image(id, &cube) == VK_SUCCESS);
    REQUIRE(r.dev->submit_once([&](VkCommandBuffer cb) {
        own::image_barrier(cb, cube.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           0, 0, VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, 6);
        for (uint32_t face = 0; face < 6; ++face) {
            const VkClearColorValue color = {{1.0f + static_cast<float>(face), 3, 6.0f - static_cast<float>(face), 1}};
            const VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, face, 1};
            vkCmdClearColorImage(cb, cube.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &color, 1, &range);
        }
        own::image_barrier(cb, cube.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                           VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                           VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, 6);
    }));
    g_place = cube.view;
    r.shared.probe = place_cube;

    VkSampler sampler = VK_NULL_HANDLE;
    VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.magFilter = si.minFilter = VK_FILTER_LINEAR;
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    REQUIRE(vkCreateSampler(d, &si, nullptr, &sampler) == VK_SUCCESS);
    VkDescriptorSetLayoutBinding slots[6] = {};
    for (uint32_t i = 0; i < 6; ++i)
        slots[i] = {i, i == 3 ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : i == 5 ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    const VkDescriptorSetLayoutCreateInfo li = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 6, slots};
    VkDescriptorSetLayout sets = VK_NULL_HANDLE;
    const VkDescriptorPoolSize sizes[3] = {{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 4}, {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}};
    const VkDescriptorPoolCreateInfo pi = {VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, 1, 3, sizes};
    VkDescriptorPool pool = VK_NULL_HANDLE;
    REQUIRE(vkCreateDescriptorSetLayout(d, &li, nullptr, &sets) == VK_SUCCESS && vkCreateDescriptorPool(d, &pi, nullptr, &pool) == VK_SUCCESS);
    const VkDescriptorSetAllocateInfo ai = {VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, pool, 1, &sets};
    VkDescriptorSet set = VK_NULL_HANDLE;
    REQUIRE(vkAllocateDescriptorSets(d, &ai, &set) == VK_SUCCESS);
    const VkPushConstantRange push = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 48};
    const VkPipelineLayoutCreateInfo pl = {VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &sets, 1, &push};
    VkPipelineLayout layout = VK_NULL_HANDLE;
    REQUIRE(vkCreatePipelineLayout(d, &pl, nullptr, &layout) == VK_SUCCESS);
    const VkShaderModuleCreateInfo mi = {VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, sizeof kFogTestComp, kFogTestComp};
    VkShaderModule shader = VK_NULL_HANDLE;
    REQUIRE(vkCreateShaderModule(d, &mi, nullptr, &shader) == VK_SUCCESS);
    VkComputePipelineCreateInfo ci = {VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, shader, "main", nullptr};
    ci.layout = layout;
    VkPipeline pipe = VK_NULL_HANDLE;
    REQUIRE(vkCreateComputePipelines(d, VK_NULL_HANDLE, 1, &ci, nullptr, &pipe) == VK_SUCCESS);
    Buffer result;
    REQUIRE(r.dev->create_buffer(12, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, MemoryUse::Readback, &result, "own test result") == VK_SUCCESS && result.mapped);

    // Colours of all kinds, from 1 m to 500 m away, and some sky.
    const Paint stripes = [](uint32_t x, uint32_t y) { return Rgb{0.1f + static_cast<float>(x % 7), 0.2f + static_cast<float>(y % 5), 0.1f + static_cast<float>((x + y) % 3)}; };
    const Image scene = r.paint(stripes);
    const Image depth = r.paint([](uint32_t x, uint32_t y) {
        const float far = 0.1f / std::pow(500.0f, static_cast<float>(x) / (kW - 1));
        return y < 4 ? Rgb{0, 0, 0} : Rgb{far, far, far};
    });
    const Image water = r.paint([](uint32_t x, uint32_t y) {   // the same place with water over a part of it
        const float far = 0.1f / std::pow(500.0f, static_cast<float>(x) / (kW - 1)), near = y > 40 ? std::max(far, 0.004f) : far;
        return y < 4 ? Rgb{0, 0, 0} : Rgb{near, near, near};
    });
    auto light = std::make_shared<own::Light>();
    light->irradiance = 7;
    own::Effects base = plain_exposure();
    base.fog.start = 5;
    base.fog.end = 300;
    base.fog.power = 0.8f;
    base.fog.curve = {{0, 0, 0}, {0.6f, 0.5f, 0.2f}, {0.9f, 1, 1}};
    base.fog.extra_saturation = 0.3f;
    base.fog.extra_stops = 0.5f;
    base.fog.saturation = 0.8f;
    base.fog.brightness = 1.1f;
    base.fog.has_origin = true;
    base.fog.origin[0] = 20;
    base.height_fog.full = 30;               // the fog is above, as in most of the game's places
    base.height_fog.none = -40;
    base.height_fog.power = 1.5f;
    base.height_fog.start = 2;
    base.height_fog.end = 200;
    base.height_fog.most = 0.8f;
    base.height_fog.saturation = 1.2f;
    base.height_fog.brightness = 0.9f;
    base.height_fog.extra_saturation = 0.4f;
    base.height_fog.extra_stops = -0.5f;
    for (size_t i = 0; i < base.height_fog.curve.size(); ++i) base.height_fog.curve[i] = std::sqrt(static_cast<float>(i) / 31.0f);
    const own::Ramp up = {{1, 2, 6}, {4, 4, 4}, {6, 3, 1}};
    const auto wait = [](VkCommandBuffer cb, VkPipelineStageFlags2 from, VkAccessFlags2 wrote, VkPipelineStageFlags2 to, VkAccessFlags2 reads) {
        const VkMemoryBarrier2 b = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr, from, wrote, to, reads};
        VkDependencyInfo di = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        di.memoryBarrierCount = 1;
        di.pMemoryBarriers = &b;
        vkCmdPipelineBarrier2(cb, &di);
    };
    // The same a thousand times darker, for an eye that is used to it: the finished mix loses colour, though its saturation is 1, and nothing is blended.
    const auto faint = [&](uint32_t x, uint32_t y) { const Rgb c = stripes(x, y); return Rgb{c.r * 1e-3f, c.g * 1e-3f, c.b * 1e-3f}; };
    const Image dim = r.paint(faint);
    uint32_t slot = 0;
    for (const auto& [wide, over, dark] : {std::tuple{false, false, false}, {true, false, false}, {false, true, false}, {true, true, false}, {false, false, true}}) {   // over: the light behind keeps its colour, and the fog is blended onto the scene itself
        for (int step = 1; step < 13; ++step) {   // each fog: none, a ramp, the place's colours. Then low fog over water: to the ground, and to the surface. Then a box, alone and with low fog
            const int kind = step < 9 ? step : step < 11 ? 3 : step == 11 ? 1 : 4;
            own::Effects e = base;
            e.tone.wide = wide;
            if (kind % 3 == 1) e.fog.ramp = up;
            if (kind % 3 == 2) e.fog.of_place = true;
            if (kind / 3 == 1) e.height_fog.ramp = up;
            if (kind / 3 == 2) e.height_fog.of_place = true;
            e.height_fog.to_ground = step != 10;
            if (step > 10) e.fog.box = {true, {5, 0, -20}, {10, 10, 15}, {8, 3, 20}, 1, 80, 0.7f, {8, 2, 1}, wide};
            e.fog.as_shown = e.height_fog.as_shown = wide;
            e.fog.own_saturation = 1.7f;
            e.height_fog.own_saturation = 0.6f;
            if (over || dark) e.fog.saturation = e.height_fog.saturation = 1;
            if (dark) {
                for (own::Ramp* ramp : {&e.fog.ramp, &e.height_fog.ramp})
                    for (auto& color : *ramp)
                        for (float& v : color) v *= 1e-3f;
                e.exposure.fixed = 50;
            }
            const bool blended = over || (dark && kind % 3 == 0);     // low fog alone takes no colour out of what is behind it
            const Image behind = dark ? dim : scene;
            const Image drawn = blended ? r.paint(dark ? Paint(faint) : Paint(stripes), kW, kH, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) : behind;
            REQUIRE(drawn);
            own::FrameScene s;
            s.light = light;
            s.effects = std::make_shared<own::Effects>(e);
            const float m[16] = {0.8f, 0, -0.6f, 0, 0, 1, 0, -2, 0, 0, 0, 0.1f, -0.6f, 0, -0.8f, 0};   // turned a little, 2 m up, a right angle from edge to edge
            own::FrameUniforms u = {};
            std::copy(std::begin(m), std::end(m), u.clip);
            u.eye[1] = 2;
            own::Context c;
            c.slot = slot++ % own::kSlots;
            c.number = ++r.frame;
            c.scene = &s;
            c.uniforms = &u;
            c.ground_depth = depth.view;
            c.extent = c.area.extent = {kW, kH};
            c.viewport = {0, static_cast<float>(kH), static_cast<float>(kW), -static_cast<float>(kH), 0, 1};
            std::memset(result.mapped, 0, 12);
            r.dev->flush_buffer(result);
            bool ready = false;
            REQUIRE(r.dev->submit_once([&](VkCommandBuffer cb) {
                c.cb = cb;
                r.fin.prepare(c, r.shared);
                const Image* fogged = r.fin.fogged(c, r.shared, drawn, step == 9 || step == 10 ? water.view : depth.view);
                ready = fogged && (fogged == &drawn) == blended && c.fog_buffer && (c.fog_place != VK_NULL_HANDLE) == (e.fog.of_place || e.height_fog.of_place);
                if (!ready) return;
                const VkDescriptorImageInfo images[4] = {{sampler, behind.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}, {sampler, step == 10 ? water.view : depth.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
                                                         {sampler, fogged->view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}, {sampler, cube.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}};
                const VkDescriptorBufferInfo buffers[2] = {{c.fog_buffer, 0, sizeof(own::FogNumbers)}, {result.buffer, 0, 12}};
                VkWriteDescriptorSet w[6] = {};
                for (uint32_t i = 0; i < 6; ++i)
                    w[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, i, 0, 1, slots[i].descriptorType, i < 3 ? &images[i] : i == 4 ? &images[3] : nullptr,
                            i == 3 ? &buffers[0] : i == 5 ? &buffers[1] : nullptr, nullptr};
                vkUpdateDescriptorSets(d, 6, w, 0, nullptr);
                wait(cb, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
                const own::ViewRays rays = own::view_rays(u);
                float p[12] = {};
                for (int i = 0; i < 3; ++i) p[i] = rays.middle[i], p[4 + i] = rays.right[i], p[8 + i] = rays.up[i];
                p[3] = rays.depth_scale;
                vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
                vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, nullptr);
                vkCmdPushConstants(cb, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof p, p);
                vkCmdDispatch(cb, kW / 8, kH / 8, 1);
                wait(cb, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);
            }));
            REQUIRE(ready);
            r.dev->invalidate_buffer(result);
            const auto* got = static_cast<const uint32_t*>(result.mapped);
            CHECK_EQ(got[0], kW * (kH - 4));
            CHECK(got[1] > got[0] / 4);          // the fog is there
            if (got[2] >= 5000) std::printf("      wide %d, over %d, dark %d, step %d: %.4f off\n", wide, over, dark, step, static_cast<double>(got[2]) * 1e-6);
            CHECK(got[2] < 5000);                // half a percent: the picture has 11 bits
        }
    }
    r.dev->wait_idle();
    vkDestroyPipeline(d, pipe, nullptr);
    vkDestroyShaderModule(d, shader, nullptr);
    vkDestroyPipelineLayout(d, layout, nullptr);
    vkDestroyDescriptorPool(d, pool, nullptr);
    vkDestroyDescriptorSetLayout(d, sets, nullptr);
    vkDestroySampler(d, sampler, nullptr);
    r.dev->destroy_buffer(result);
    g_place = VK_NULL_HANDLE;
    r.dev->destroy_image(cube);
}

// The sky's light over the edges of far things, against the same steps worked out here: half size, then four sizes, each softened across and upright.
NXTEST(sky_over_far_things) {
    struct Grey {
        int w, h;
        std::vector<float> v;
        float at(int x, int y) const { return v[static_cast<size_t>(std::clamp(y, 0, h - 1) * w + std::clamp(x, 0, w - 1))]; }
        float read(float u, float t) const {
            const float x = u * static_cast<float>(w) - 0.5f, y = t * static_cast<float>(h) - 0.5f, a = x - std::floor(x), b = y - std::floor(y);
            const int i = static_cast<int>(std::floor(x)), j = static_cast<int>(std::floor(y));
            return (at(i, j) * (1 - a) + at(i + 1, j) * a) * (1 - b) + (at(i, j + 1) * (1 - a) + at(i + 1, j + 1) * a) * b;
        }
    };
    const auto make = [](int w, int h, auto&& f) {
        Grey g{w, h, {}};
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) g.v.push_back(f(x, y));
        return g;
    };
    const auto soften = [&](const Grey& from, int w, int h, bool upright) {
        return make(w, h, [&](int x, int y) {
            const float u = (static_cast<float>(x) + 0.5f) / static_cast<float>(w), t = (static_cast<float>(y) + 0.5f) / static_cast<float>(h);
            float sum = 0;
            constexpr float kAt[5] = {-3.2307692f, -1.3846154f, 0, 1.3846154f, 3.2307692f}, kOf[5] = {0.0702703f, 0.3162162f, 0.2270270f, 0.3162162f, 0.0702703f};
            for (int i = 0; i < 5; ++i) sum += kOf[i] * (upright ? from.read(u, t + kAt[i] / static_cast<float>(h)) : from.read(u + kAt[i] / static_cast<float>(w), t));
            return sum;
        });
    };
    // The wall covers the middle: pixels 32 to 95 and 24 to 71. 1: sky.
    const auto solid = [](int x, int y) { return x >= 32 && x < 96 && y >= 24 && y < 72; };
    std::vector<Grey> levels;
    Grey from = make(kW / 2, kH / 2, [&](int x, int y) { return solid(2 * x, 2 * y) ? 0.0f : 1.0f; });
    for (int l = 0; l < 4; ++l) {
        const int w = static_cast<int>(kW) >> (l + 2), h = static_cast<int>(kH) >> (l + 2);
        levels.push_back(from = soften(soften(from, w, h, false), w, h, true));
    }

    Rig r;
    REQUIRE(r.make());
    World w(r);
    REQUIRE(w.ok);
    own::Effects clear = plain_exposure();
    clear.sky.ramp = {{500, 500, 500}, {500, 500, 500}};
    const std::vector<uint8_t> plain = w.show(clear, 20, 10);
    REQUIRE(!plain.empty());
    const auto wall_at = [&](uint32_t x, uint32_t y) {   // the wall's light: what is shown as it is
        float low = 0, high = 4;
        for (int i = 0; i < 40; ++i) (shown_light(0.5f * (low + high), clear) < static_cast<float>(at(plain, x, y)[1]) ? low : high) = 0.5f * (low + high);
        return 0.5f * (low + high);
    };
    const auto check = [&](const own::Effects& e, float share) {
        const std::vector<uint8_t> px = w.show(e, 20, 10);
        REQUIRE(!px.empty());
        CHECK(near(at(px, 64, 2)[1], shown(500, e), 1) && near(at(px, 10, 48)[1], shown(500, e), 1));   // the sky itself gets nothing
        float changed = 0;
        for (const auto& [x, y] : {std::pair{33, 48}, {38, 48}, {64, 25}, {48, 40}, {94, 70}, {64, 48}}) {
            const float u = (static_cast<float>(x) + 0.5f) / kW, t = (static_cast<float>(y) + 0.5f) / kH, c = wall_at(x, y);
            float cover = 0;
            for (size_t l = 0; l < 4; ++l) cover += levels[l].read(u, t) * e.rim.weights[l];
            const float expect = c + share * (c * (1 - cover) + cover * 500 / kUnit * e.rim.gain - c);
            CHECK(near(at(px, x, y)[1], shown_light(expect, e), 2));
            changed = std::max(changed, std::abs(shown_light(expect, e) - shown_light(c, e)));
        }
        CHECK(share == 0 || changed > 10);
    };
    own::Effects e = clear;
    e.rim.amount = 1;
    e.rim.start = e.rim.end = 0;
    for (size_t l = 0; l < 4; ++l) {              // each size alone
        for (size_t i = 0; i < 4; ++i) e.rim.weights[i] = i == l ? 1.0f : 0.0f;
        check(e, 1);
    }
    e.rim.weights[0] = 1 / 3.0f;                      // the city's: a tight edge and a wide veil
    e.rim.weights[3] = 2 / 3.0f;
    e.rim.amount = 0.5f;
    e.rim.gain = 2;
    check(e, 0.5f);
    e.soft_glow.amount = 1e-6f;                   // too little to be seen, but it needs the fog's step before the last one
    check(e, 0.5f);
    e.soft_glow.amount = 0;
    e.rim.start = 10;                             // half of it at the wall, along the camera's axis
    e.rim.end = 30;
    check(e, 0.25f);
    std::swap(e.rim.start, e.rim.end);            // turned round it is complete near, and gets less with the way
    check(e, 0.25f);
    e.rim.start = 15;
    e.rim.end = 5;                                // nothing so far
    check(e, 0);
    e.rim.end = 30;
    e.rim.start = 21;                             // nothing so near
    check(e, 0);
    const std::vector<uint8_t> turned = w.show(e, 20, 10, false), split = w.show(e, 20, 10, true, true);   // the first row is the bottom; half of the picture
    CHECK(!turned.empty() && !split.empty());
    // With height fog and exposure it does not change its place: the fog lies over it.
    e.rim.start = 0;
    e.height_fog.ramp = in_scene(own::Ramp{{0, 0, 480}, {0, 0, 480}});
    e.height_fog.full = 100;
    e.height_fog.none = 200;
    e.height_fog.end = 1;
    e.height_fog.curve.fill(1.0f);
    const std::vector<uint8_t> under = w.show(e, 20, 10);
    REQUIRE(!under.empty());
    CHECK(at(under, 33, 48)[1] < 3 && near(at(under, 33, 48)[2], shown(480, e), 3));

    // In caves: the finished picture's light. The open sky only adds it. A mark on the wall gives the wall's light there and covers with it, and gets none.
    const auto marked = [](int x, int y) { return x >= 48 && x < 80 && y >= 36 && y < 60; };
    const float wall = wall_at(64, 48);
    constexpr float kNoSky = 0.428f;              // what the picture is cleared to
    std::vector<Grey> cover, color[3];            // color: with the mark, without, and with the mark but no sky
    const auto four = [&](Grey g, std::vector<Grey>& to) {
        for (int l = 0; l < 4; ++l) {
            const int w = static_cast<int>(kW) >> (l + 2), h = static_cast<int>(kH) >> (l + 2);
            to.push_back(g = soften(soften(g, w, h, false), w, h, true));
        }
    };
    four(make(kW / 2, kH / 2, [&](int x, int y) { return marked(2 * x, 2 * y) ? 1.0f : 0.0f; }), cover);
    for (const bool without : {false, true})
        four(make(kW / 2, kH / 2, [&](int x, int y) { return !solid(2 * x, 2 * y) ? 500 / kUnit : !without && marked(2 * x, 2 * y) ? wall : 0.0f; }), color[without]);
    four(make(kW / 2, kH / 2, [&](int x, int y) { return !solid(2 * x, 2 * y) ? kNoSky : marked(2 * x, 2 * y) ? wall : 0.0f; }), color[2]);
    own::Effects cave = clear;
    cave.tone.wide = false;                       // the plain sky is no grey: shown in the space it is in, whichever that is
    cave.rim.of_picture = true;
    cave.rim.amount = 1;
    cave.rim.start = cave.rim.end = 0;
    cave.rim.gain = 0.5f;
    cave.rim.weights[0] = 0.25f;
    cave.rim.weights[3] = 0.75f;
    const auto check_cave = [&](const own::Effects& e, bool mark, bool top_first) {
        const bool sky = e.sky.ramp.size() > 1;
        const std::vector<uint8_t> px = w.show(e, 20, 10, top_first);
        REQUIRE(!px.empty());
        float changed = 0;
        for (const auto& [x, y] : {std::pair{33, 48}, {38, 48}, {45, 47}, {64, 25}, {64, 33}, {84, 48}, {94, 70}, {64, 48}, {50, 38}}) {
            const uint32_t row = static_cast<uint32_t>(top_first ? y : static_cast<int>(kH) - 1 - y);
            const float u = (static_cast<float>(x) + 0.5f) / kW, t = (static_cast<float>(y) + 0.5f) / kH, c = wall_at(static_cast<uint32_t>(x), static_cast<uint32_t>(y));
            float covered = 0, light = 0;
            for (size_t l = 0; l < 4; ++l) {
                covered += mark ? cover[l].read(u, t) * e.rim.weights[l] : 0;
                light += color[!sky ? 2 : !mark][l].read(u, t) * e.rim.weights[l];
            }
            const float expect = mark && marked(x, y) ? c : c * (1 - covered) + light * e.rim.gain;
            CHECK(near(at(px, static_cast<uint32_t>(x), row)[1], shown_light(expect, e), 2));
            changed = std::max(changed, std::abs(shown_light(expect, e) - shown_light(c, e)));
        }
        CHECK(near(at(px, 10, 48)[1], sky ? shown(500, e) : shown_light(kNoSky, e), 1));   // the sky itself gets nothing
        CHECK(changed > 10);
    };
    check_cave(cave, false, true);
    w.mark[0] = 19.9f;                            // 32 x 24 pixels
    w.mark[1] = 19.9f * 0.25f;
    check_cave(cave, true, true);
    check_cave(cave, true, false);
    // Its side edges move by half a pixel, from 47.25 to 46.75 and from 80.75 to 81.25: it covers the same pixels, and the same light comes from it.
    const auto wide = [&](float half, bool top_first) { return w.mark[1] = 19.9f * half / 64, w.show(cave, 20, 10, top_first); };
    for (const bool top_first : {true, false}) {
        const std::vector<uint8_t> before = wide(16.75f, top_first), after = wide(17.25f, top_first);
        CHECK(!before.empty() && before == after);
        CHECK(wide(17.75f, top_first) != after);
    }
    w.mark[1] = 19.9f * 0.25f;
    own::Effects deep = cave;                     // with neither sky nor fog
    deep.sky.ramp.clear();
    check_cave(deep, true, true);
    w.mark[0] = 21;                               // behind the wall: it does not count
    check_cave(cave, false, true);
    // The copy that says where the opening is has one point for four of the picture. A post in front of it that begins in the second column of such a
    // point gets the light in this column too. One that is seen through the opening gets none anywhere, before the wall and before the sky.
    own::Effects dark = cave;
    dark.rim.amount = 0;
    w.mark[0] = 19.9f;
    w.posts = {{5, 16 / 64.0f, 0, 5 / 64.0f, 8 / 48.0f}};                     // columns 75 to 84
    const std::vector<uint8_t> post = w.show(cave, 20, 10), post_plain = w.show(dark, 20, 10);
    REQUIRE(!post.empty() && !post_plain.empty());
    const auto gets = [](const std::vector<uint8_t>& with, const std::vector<uint8_t>& without, uint32_t x, uint32_t y) { return at(with, x, y)[1] - at(without, x, y)[1]; };
    CHECK(std::abs(gets(post, post_plain, 76, 48)) > 10);
    CHECK(near(gets(post, post_plain, 75, 48), gets(post, post_plain, 76, 48), 3));
    CHECK_EQ(gets(post, post_plain, 74, 48), 0);
    w.posts[0][0] = 19;                                                       // also one that stands just before the opening
    const std::vector<uint8_t> close_by = w.show(cave, 20, 10), close_plain = w.show(dark, 20, 10);
    REQUIRE(!close_by.empty() && !close_plain.empty());
    CHECK(std::abs(gets(close_by, close_plain, 80, 48)) > 10);
    CHECK(near(gets(close_by, close_plain, 75, 48), gets(close_by, close_plain, 76, 48), 3));
    CHECK_EQ(gets(close_by, close_plain, 74, 48), 0);
    w.posts.clear();
    // An opening with a soft foot: from its middle, which is its origin here, up to 2 metres above it, rows 47 to 43, it gets less and less of the light.
    own::Effects soft = cave;
    soft.rim.foot = 2;
    const std::vector<uint8_t> hard_px = w.show(cave, 20, 10), soft_px = w.show(soft, 20, 10), plain_px = w.show(dark, 20, 10);
    REQUIRE(!hard_px.empty() && !soft_px.empty() && !plain_px.empty());
    const auto softly = [&](uint32_t y) { return std::abs(gets(soft_px, plain_px, 64, y)); };
    CHECK_EQ(gets(hard_px, plain_px, 64, 38), 0);
    CHECK_EQ(gets(hard_px, plain_px, 64, 57), 0);
    CHECK_EQ(softly(38), 0);
    CHECK_EQ(softly(42), 0);
    CHECK(softly(57) > 10);
    for (uint32_t y = 42; y < 49; ++y) CHECK(softly(y + 1) + 1 >= softly(y) && softly(y + 1) < softly(y) + softly(57) / 2);
    w.mark[0] = 10;
    w.mark[1] = 10 * 0.25f;
    w.posts = {{15, 2 / 64.0f, 0, 5 / 64.0f, 5 / 48.0f}};                     // columns 61 to 70, rows 43 to 52
    for (const bool sky : {false, true}) {
        if (sky) w.bars = {{0.5f, 0, 0.125f, 0.5f}};                          // the wall is only beside the opening: columns 88 to 103
        const std::vector<uint8_t> px = w.show(cave, 20, 10), without = w.show(dark, 20, 10);
        REQUIRE(!px.empty() && !without.empty());
        int changed = 0;
        for (uint32_t y = 36; y < 60; ++y)
            for (uint32_t x = 48; x < 80; ++x) changed += gets(px, without, x, y) != 0;
        CHECK_EQ(changed, 0);
        CHECK(gets(px, without, 90, 48) != 0);
        CHECK(sky == (std::abs(at(without, 58, 48)[1] - at(without, 66, 48)[1]) > 10));      // what is behind the post
    }
    w.bars.clear();
    w.posts.clear();
    // Fog by distance lies over the opening before its light goes on its way.
    w.mark[0] = 19.9f;
    w.mark[1] = 19.9f * 0.25f;
    cave.fog.ramp = {{300, 300, 300}, {300, 300, 300}};
    cave.fog.start = 0;
    cave.fog.end = 1;
    const std::vector<uint8_t> misty = w.show(cave, 20, 10);
    REQUIRE(!misty.empty());
    float covered = 0, light = 0;
    for (size_t l = 0; l < 4; ++l) {
        const float u = 84.5f / kW, t = 48.5f / kH;
        covered += cover[l].read(u, t) * cave.rim.weights[l];
        light += (color[1][l].read(u, t) + cover[l].read(u, t) * 300 / kUnit) * cave.rim.weights[l];
    }
    CHECK(near(at(misty, 84, 48)[1], shown_light(300 / kUnit * (1 - covered) + light * 0.5f, cave), 2));
    CHECK(near(at(misty, 64, 48)[1], shown(300, cave), 2));

    // When nothing wants them any more its ten pictures go, also when no frame keeps its depth.
    const auto images = [] {
        for (const auto& [name, count] : gauge_read_all())
            if (name == "vk.images") return count;
        return int64_t{-1};
    };
    const int64_t with = images();
    CHECK(with >= 10);
    w.mark[1] = 0;
    w.frames = 620;
    CHECK(!w.show(clear, 20, 10).empty());
    CHECK(images() == with - 10);

    // With local contrast the wall gets the sky as the picture has it, pressed, whether the exposure is known before the picture or measured on it.
    w.frames = 5;
    own::Effects hall = clear;
    hall.sky.ramp = {{1600, 1600, 1600}, {1600, 1600, 1600}};
    hall.exposure.automatic = true;
    hall.exposure.slope = 0;
    hall.exposure.bias = std::log2(100 / 3.14159265f) + 3;    // 100 becomes 0.18, and the sky is four stops brighter
    for (const bool known : {false, true}) {
        if (known) {
            auto noon = std::make_shared<own::Light>();
            *noon = {{0.6f, 0.8f, 0}, {2000, 2000, 2000}, {400, 400, 400}, {9, 9, 9}};
            w.light = noon;
            hall.exposure.by_light = true;
        }
        hall.rim.amount = 0;
        hall.exposure.bright_contrast = 1;
        const std::vector<uint8_t> before = w.show(hall, 20, 10);
        hall.exposure.bright_contrast = 0.5f;
        const std::vector<uint8_t> without = w.show(hall, 20, 10);
        hall.rim.amount = 1;
        hall.rim.start = hall.rim.end = 0;
        hall.rim.weights[0] = 0.4f;
        hall.rim.weights[3] = 0.6f;
        const std::vector<uint8_t> with = w.show(hall, 20, 10);
        REQUIRE(!before.empty() && !without.empty() && !with.empty());
        const auto light = [&](const std::vector<uint8_t>& px, uint32_t x, uint32_t y) {
            float low = 0, high = 4;
            for (int i = 0; i < 40; ++i) (shown_light(0.5f * (low + high), hall) < static_cast<float>(at(px, x, y)[1]) ? low : high) = 0.5f * (low + high);
            return 0.5f * (low + high);
        };
        const float sky = light(without, 10, 48);
        CHECK(sky < 0.4f * light(before, 10, 48));
        for (const auto& [x, y] : {std::pair{33, 48}, {38, 48}, {64, 25}, {48, 40}, {94, 70}, {64, 48}}) {
            float cover = 0;
            for (size_t l = 0; l < 4; ++l) cover += levels[l].read((static_cast<float>(x) + 0.5f) / kW, (static_cast<float>(y) + 0.5f) / kH) * hall.rim.weights[l];
            CHECK(near(at(with, x, y)[1], shown_light(light(without, x, y) * (1 - cover) + cover * sky, hall), 3));
        }
    }
}

// Above 720 lines, which the game draws on a TV, that light reaches as far as a share of the picture: each size alone, and all together.
NXTEST(black_sky_over_far_things) {
    // A sky that gives no light still takes from what is before it, as much from a red wall as from any other. The fog's saturation asks for a second picture.
    Rig r;
    REQUIRE(r.make());
    World w(r);
    REQUIRE(w.ok);
    own::Effects with_sky = plain_exposure();
    with_sky.exposure.fixed = 0.002f;
    with_sky.tone.wide = false;
    with_sky.sky.ramp = {{500, 500, 500}, {500, 500, 500}};
    with_sky.fog.ramp = {{0, 0, 480}, {0, 0, 480}};
    with_sky.fog.start = 1000;                            // none of it is seen
    with_sky.fog.end = 2000;
    with_sky.fog.saturation = 0.5f;
    with_sky.rim.amount = 0.5f;
    with_sky.rim.start = with_sky.rim.end = 0;
    with_sky.rim.gain = 0;
    with_sky.rim.weights[0] = 0;
    with_sky.rim.weights[3] = 1;
    own::Effects without = with_sky;
    without.rim.amount = 0;
    int green[2][2] = {};
    for (const bool red : {false, true}) {
        auto light = std::make_shared<own::Light>();
        for (auto* c : {light->sun_color, light->sky_color, light->ground_color}) c[0] = red ? 4000.0f : 0.0f, c[1] = 300, c[2] = 0;
        w.light = light;
        for (const bool rim : {false, true}) {
            const std::vector<uint8_t> px = w.show(rim ? with_sky : without, 20, 10);
            REQUIRE(!px.empty());
            green[red][rim] = at(px, 36, 48)[1];
        }
    }
    std::printf("      green: a wall without red %d, with the rim %d; a red one %d and %d\n", green[0][0], green[0][1], green[1][0], green[1][1]);
    CHECK(green[0][0] < 250 && green[0][1] > 5 && green[0][1] < green[0][0] - 10);
    CHECK(near(static_cast<uint8_t>(green[1][0]), static_cast<float>(green[0][0]), 1) && near(static_cast<uint8_t>(green[1][1]), static_cast<float>(green[0][1]), 1));
}

NXTEST(sky_over_far_things_at_any_size) {
    Rig r;
    REQUIRE(r.make());
    World w(r);
    REQUIRE(w.ok);
    own::Effects e = plain_exposure();
    e.sky.ramp = {{500, 500, 500}, {500, 500, 500}};
    e.rim.amount = 1;
    e.rim.start = e.rim.end = 0;
    const auto lines = [&](uint32_t n) {                   // on the wall, which begins at 32: nearer and nearer to its middle
        w.size = {n / 3 * 4, n};
        const std::vector<uint8_t> px = w.show(e, 20, 10);
        CHECK(!px.empty());
        std::array<int, 4> a = {};
        if (!px.empty()) a = {at(px, 32, 48)[1], at(px, 34, 48)[1], at(px, 40, 48)[1], at(px, 64, 48)[1]};
        return a;
    };
    for (size_t l = 0; l < 5; ++l) {
        for (size_t i = 0; i < 4; ++i) e.rim.weights[i] = l == 4 ? 0.25f : i == l ? 1.0f : 0.0f;
        const auto wanted = lines(720), hand = lines(540);
        std::printf("      size %zu: %d %d %d %d with 720 lines, %d %d %d %d with 540\n", l, wanted[0], wanted[1], wanted[2], wanted[3], hand[0], hand[1], hand[2], hand[3]);
        CHECK(wanted[0] >= wanted[3] + 19);              // 21 on NVIDIA's cards, 20 on Intel's, which round the wall up
        CHECK(l == 0 || hand[1] + hand[2] > wanted[1] + wanted[2]);      // fewer lines: a number of points, as in the game
        for (const uint32_t n : {900u, 1050u, 1080u, 1200u, 1440u, 2160u}) {
            const auto got = lines(n);
            bool same = true;
            for (size_t i = 0; i < 4; ++i) same = same && std::abs(got[i] - wanted[i]) <= (i ? 3 : 8);   // at 32 the wall's own edge is in the pixel
            if (!same) std::printf("      %u lines, size %zu: %d %d %d %d, not %d %d %d %d\n", n, l, got[0], got[1], got[2], got[3], wanted[0], wanted[1], wanted[2], wanted[3]);
            CHECK(same);
        }
        e.glow_as_drawn = true;                            // [gfx] own_glow_width = picture: a number of points here too
        CHECK(lines(720) == wanted);
        const auto narrow = lines(1440);
        CHECK(narrow[1] <= wanted[1] && narrow[2] <= wanted[2] && (l == 0 || narrow[1] + narrow[2] + 3 < wanted[1] + wanted[2]));
        e.glow_as_drawn = false;
    }
    // Thin gaps with sky in them, right of a dark wall, one in five lines of the half picture, which has 5 lines to 3 points here: the same light on the wall
    // in whichever lines they are. With one read to a point some lines would count two thirds and others four.
    constexpr uint32_t kHigh = 1200, kGap = 10;
    w.size = {kHigh / 3 * 4, kHigh};
    w.light = std::make_shared<own::Light>(own::Light{{0, 1, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0}});
    e.sky.ramp = {{2, 2, 2}, {2, 2, 2}};                   // with a light of its own the scene is in that light's units
    for (size_t i = 0; i < 4; ++i) e.rim.weights[i] = i < 2 ? 0.5f : 0.0f;
    std::array<int, 3> first = {};
    for (uint32_t row = 0; row < 5; ++row) {
        w.bars = {{-0.5f, 0, 0.5f, 1}};
        const auto up = [](uint32_t line) { return 1 - 2 * static_cast<float>(line) / static_cast<float>(kHigh); };
        const auto bar = [&](uint32_t from, uint32_t to) { if (to > from) w.bars.push_back({0.5f, 0.5f * (up(from) + up(to)), 0.5f, 0.5f * (up(from) - up(to))}); };
        for (uint32_t line = 0; line < kHigh; line += kGap) {   // each gap is two lines high, where the half picture looks at the depth
            bar(line, line + 2 * row);
            bar(line + 2 * row + 2, line + kGap);
        }
        const std::vector<uint8_t> px = w.show(e, 20, 10);
        REQUIRE(!px.empty());
        const std::array<int, 3> got = {at(px, 63, 48)[1], at(px, 62, 48)[1], at(px, 61, 48)[1]};
        std::printf("      gaps from line %u: %d %d %d, the bare wall %d\n", 2 * row, got[0], got[1], got[2], at(px, 20, 48)[1]);
        if (!row) first = got;
        CHECK(got[0] > at(px, 20, 48)[1] + 30 && got[0] < 220);
        for (size_t i = 0; i < 3; ++i) CHECK(std::abs(got[i] - first[i]) <= 3);
    }
}

// A camera that is no camera: no sky and no fog, but a picture, and no read outside the tables (robust access is off in the game's device).
NXTEST(bad_camera) {
    Rig r;
    REQUIRE(r.make());
    World w(r);
    REQUIRE(w.ok);
    own::Effects e = plain_exposure();
    e.sky.ramp = {{60, 60, 60}, {420, 420, 420}};
    e.fog.ramp = in_scene(own::Ramp{{0, 0, 480}, {0, 0, 480}});
    e.fog.end = 100;
    const float good[16] = {1, 0, 0, 0, 0, 1, 0, -2, 0, 0, 0, 0.1f, 0, 0, -1, 0};
    const float inf = std::numeric_limits<float>::infinity(), nan = std::numeric_limits<float>::quiet_NaN();
    const auto with = [&](std::initializer_list<std::pair<int, float>> changes) {
        std::array<float, 16> m;
        std::copy_n(good, 16, m.data());
        for (const auto& [i, v] : changes) m[i] = v;
        return m;
    };
    const auto rays = [](const std::array<float, 16>& m) {
        own::FrameUniforms u = {};
        std::copy_n(m.data(), 16, u.clip);
        return own::view_rays(u);
    };
    CHECK(rays(with({})).ok);
    std::vector<std::array<float, 16>> bad = {with({{0, nan}}), with({{7, inf}}), with({{0, 1e30f}, {5, 1e30f}}), with({{0, 0}}), with({{14, 0}}), with({{0, 1e-30f}, {5, 1e-30f}}),
                                              with({{11, nan}}), std::array<float, 16>{}};
    for (const auto& m : bad) {
        CHECK(!rays(m).ok);
        w.camera = m.data();
        CHECK(!w.show(e, 10, 2).empty());
    }
    w.camera = nullptr;
    const std::vector<uint8_t> again = w.show(e, 10, 2);
    REQUIRE(!again.empty());
    CHECK(at(again, 64, 2)[1] > 20);          // the sky is back
}

// ---- Particles ------------------------------------------------------------------------------------------------------------------
namespace {
// One effect: what a test does not set is a plain white square that faces the camera and lets nothing through.
struct Effect {
    own::ParticleKind kind;
    std::shared_ptr<own::ParticleMesh> mesh;
    own::ParticleEmitter emitter;
    own::ParticleSet set;                 // of its own, in the middle of its first particle
    std::vector<own::Particle> list;
    std::vector<own::ParticleTint> tints; // one for each, or none
    Effect(float x, float y, float z, float size) { add(x, y, z, size); }
    own::Particle& add(float x, float y, float z, float size) { return list.emplace_back(own::Particle{{x, y, z}, 10, {0, 0, 0}, 0, {size, size, size}, 1, {0.25f, 0.25f, 0.25f, 0.25f}, {0, 0, 0}, own::kNoAxes}); }
    Effect& color(float r, float g, float b, float a = 1) {
        const float c[4] = {r, g, b, a};
        std::copy_n(c, 4, emitter.color[0]);
        return *this;
    }
    Effect& blend(own::ParticleBlend b) { kind.look.blend = b; return *this; }
};
own::Effects with(const own::Effects& e, std::initializer_list<Effect> effects) {
    auto p = std::make_shared<own::Particles>();
    for (const Effect& f : effects) {
        own::ParticleEmitter& to = p->emitters.emplace_back(f.emitter);
        to.kind = static_cast<uint32_t>(p->kinds.size());
        p->kinds.push_back(std::make_shared<own::ParticleKind>(f.kind));
        if (f.mesh) {
            to.mesh = static_cast<uint32_t>(p->meshes.size());
            p->meshes.push_back(f.mesh);
        }
        to.first = static_cast<uint32_t>(p->particles.size());
        to.count = static_cast<uint32_t>(f.list.size());
        if (!(to.time > 0)) to.time = 5;
        to.set = static_cast<uint32_t>(p->sets.size());
        own::ParticleSet& set = p->sets.emplace_back(f.set);
        if (!f.list.empty() && !set.place[0] && !set.place[1] && !set.place[2]) std::copy_n(f.list[0].place, 3, set.place);
        p->particles.insert(p->particles.end(), f.list.begin(), f.list.end());
        if (!f.tints.empty()) to.first_tint = static_cast<uint32_t>(p->tints.size());
        p->tints.insert(p->tints.end(), f.tints.begin(), f.tints.end());
    }
    own::Effects out = e;
    out.particles = p;
    return out;
}
float shown_as(float v, const own::Effects& e) { return srgb(curve(v, e.tone, e.tone.white) / e.tone.white); }   // light as the game gives it for its picture
constexpr float kBehind = 200 / kUnit;        // the sky of these tests
own::Effects even_sky() {
    own::Effects e = plain_exposure();
    e.sky.ramp = {{200, 200, 200}, {200, 200, 200}};
    return e;
}
using Blend = own::ParticleBlend;
using Look = own::ParticleLook;
}  // namespace

NXTEST(particles_blend) {
    Rig r;
    REQUIRE(r.make());
    World w(r);
    REQUIRE(w.ok);
    const own::Effects e = even_sky();
    const std::vector<uint8_t> none = w.show(e, 10, 0.2f);
    REQUIRE(!none.empty());
    CHECK(near(at(none, 50, 48)[0], shown_as(kBehind, e), 2));
    // The last three give their colour whole, whatever their alpha is.
    const struct { Blend blend; float value; } modes[] = {{Blend::Over, kBehind * 0.5f + 0.2f}, {Blend::Add, kBehind + 0.2f}, {Blend::Subtract, kBehind - 0.2f},
                                                         {Blend::Screen, kBehind * 0.6f + 0.4f}, {Blend::Multiply, kBehind * 0.4f}, {Blend::Whole, kBehind * 0.5f + 0.4f}};
    for (const auto& m : modes) {
        const std::vector<uint8_t> px = w.show(with(e, {Effect(0, 2, -5, 4).color(0.4f, 0.4f, 0.4f, 0.5f).blend(m.blend)}), 10, 0.2f);
        REQUIRE(!px.empty());
        CHECK(near(at(px, 50, 48)[0], shown_as(m.value, e), 3));
        CHECK_EQ(at(px, 20, 48)[0], at(none, 20, 48)[0]);   // 4 wide at a distance of 5: 51 pixels
        CHECK_EQ(at(px, 50, 20)[0], at(none, 50, 20)[0]);
    }
    // A colour below nothing takes light away, where the look says so.
    for (const auto& [blend, more, value] : {std::tuple{Blend::Over, 1, kBehind * 0.5f - 0.1f}, {Blend::Add, 1, kBehind - 0.1f}, {Blend::Subtract, 1, kBehind + 0.1f}, {Blend::Add, 0, kBehind}}) {
        Effect f = Effect(0, 2, -5, 4).color(-0.2f, -0.2f, -0.2f, 0.5f).blend(blend);
        f.kind.look.more = more ? Look::kTakesLight : 0;
        const std::vector<uint8_t> px = w.show(with(e, {f}), 10, 0.2f);
        REQUIRE(!px.empty());
        CHECK(near(at(px, 50, 48)[0], shown_as(value, e), 3));
        f.color(-9, -9, -9).kind.look.pictures = 0;
        const std::vector<uint8_t> all = w.show(with(e, {f}), 10, 0.2f);
        REQUIRE(!all.empty());
        CHECK_EQ(at(all, 50, 48)[0], blend == Blend::Subtract ? 255 : more ? 0 : at(none, 50, 48)[0]);
    }
    // What comes later finds nothing there, and not less: of another pass, of the same, of the same emitter, and also where the dark one is hidden by its own depth.
    enum Dark { Early, Before, Over, Takes, Writes, Same };
    for (const Dark how : {Early, Before, Over, Takes, Writes, Same}) {
        Effect eats = Effect(0, 2, -5, 4).color(-9, -9, -9).blend(how == Over ? Blend::Over : Blend::Add), after = Effect(0, 2, -5, 4).color(0.4f, 0.4f, 0.4f).blend(Blend::Add);
        eats.kind.look.more = Look::kTakesLight;
        if (how == Early) eats.emitter.pass = own::ParticlePass::Early;
        if (how == Takes) {
            eats.color(9, 9, 9).blend(Blend::Subtract).kind.look.more = 0;
            eats.add(0, 2, -5, 4);
        }
        if (how == Writes) {
            eats.kind.writes_depth = true;
            eats.kind.look.test = own::ParticleTest::Nearer;
        }
        if (how == Same) {         // a dark one with a bright one over it, and a third that shows that the first two are not simply left out
            eats.color(1, 1, 1);
            for (int i = 0; i < 2; ++i) eats.add(0, 2, -5, 4);
            eats.tints = {{-9, -9, -9, 1}, {0.3f, 0.3f, 0.3f, 1}, {0.1f, 0.1f, 0.1f, 1}};
        }
        const std::vector<uint8_t> later = w.show(how == Same ? with(e, {eats}) : with(e, {eats, after}), 10, 0.2f);
        REQUIRE(!later.empty());
        if (!near(at(later, 50, 48)[0], shown_as(0.4f, e), 3)) std::printf("      dark %d: %d and not %.0f\n", how, at(later, 50, 48)[0], shown_as(0.4f, e));
        CHECK(near(at(later, 50, 48)[0], shown_as(0.4f, e), 3));
        CHECK_EQ(at(later, 20, 48)[0], at(none, 20, 48)[0]);
    }
    // Also within one particle: its mesh has a bright layer over a dark one. A large one is not cut after each of its triangles, there would be no end to it.
    REQUIRE(!w.show(e, 10, 0.2f).empty());
    const uint32_t others = w.own.stats().draws;
    for (const auto& [layers, high] : {std::pair{1, 0.0f}, {2, 0.1f}, {3, 0.1f}, {2, 0.0f}, {400, 0.1f}}) {   // without a height they all lie in one plane
        const auto mesh = std::make_shared<own::ParticleMesh>();
        mesh->radius = 0.9f;
        for (int layer = 0; layer < layers; ++layer)
            for (const auto& [x, y] : {std::pair{-0.5f, -0.5f}, {0.5f, -0.5f}, {0.5f, 0.5f}, {-0.5f, -0.5f}, {0.5f, 0.5f}, {-0.5f, 0.5f}}) {
                const uint8_t taken = layer == layers - 1 ? 0 : 255;
                mesh->triangles.push_back({{x, y, high * layer / layers}, {0, 0, 1}, {0, 0}, {taken, taken, taken, 255}});
            }
        Effect f = Effect(0, 2, -5, 4).color(0.4f, 0.4f, 0.4f).blend(Blend::Add);
        f.mesh = mesh;
        f.kind.look.more = Look::kTakesLight;
        f.kind.look.color_mix[2] = own::ParticleMix::Subtract;
        const std::vector<uint8_t> px = w.show(with(e, {f}), 10, 0.2f);
        REQUIRE(!px.empty());
        const uint32_t cuts = w.own.stats().draws - others;   // of the last picture, each piece with its cut
        CHECK_EQ(cuts, 2u * (layers == 1 ? 1 : layers < 400 ? 2 * layers : 62));
        if (layers == 1) CHECK(near(at(px, 50, 48)[0], shown_as(kBehind + 0.4f, e), 3));
        else if (layers < 400) CHECK(near(at(px, 50, 48)[0], shown_as(0.4f, e), 3));
        if (layers < 400) continue;
        // A crowd of them shares the pieces of the picture, also with others between them that end the draws.
        own::Effects many = with(e, {f, Effect(0, 2, -5, 1).color(0, 0, 0, 0.01f)});
        auto p = std::make_shared<own::Particles>(*many.particles);
        for (uint32_t i = 1; i < 40; ++i) {
            for (int k = 0; k < 2; ++k) p->emitters.push_back(p->emitters[k]);
            p->sets.push_back(p->sets[0]);
            p->sets.back().place[2] -= 0.01f * i;
            for (int k = 1; k < 3; ++k) p->emitters[p->emitters.size() - k].set = static_cast<uint32_t>(p->sets.size() - 1);
        }
        p->emitters[1].set = 0;
        many.particles = p;
        REQUIRE(!w.show(many, 10, 0.2f).empty());
        CHECK_EQ(w.own.stats().draws - others, 40u * (2 * 6 + 1));
    }
    // A flat one of many small triangles side by side, turned out of the axes, is one layer, also where it would be drawn out along its way but rests. It is not
    // with a large triangle over some of them, or one from far away with only its tip over the first, nor where it goes and is bent by that.
    enum Flat { Alone, Covered, Tip, Rests, Goes };
    for (const Flat how : {Alone, Covered, Tip, Rests, Goes}) {
        const auto mesh = std::make_shared<own::ParticleMesh>();
        mesh->radius = 1.6f;
        const auto corner = [&](float a, float b) { mesh->triangles.push_back({{0.8f * a - 0.6f * b, 0.6f * a + 0.8f * b, 0}, {0, 0, 1}, {0, 0}, {0, 0, 0, 255}}); };
        for (int i = 0; i < 20 * 16; ++i)
            for (const auto& [x, y] : {std::pair{0, 0}, {1, 0}, {1, 1}, {0, 0}, {1, 1}, {0, 1}}) corner((i % 20 + x) / 20.0f - 0.5f, (i / 20 + y) / 16.0f - 0.5f);
        if (how == Covered)
            for (const auto& [x, y] : {std::pair{-0.2f, -0.45f}, {0.45f, -0.45f}, {0.45f, -0.3f}}) corner(x, y);
        if (how == Tip)
            for (const auto& [x, y] : {std::pair{-1.2f, 0.9f}, {-1.08f, 1.06f}, {-0.46f, 0.47f}}) corner(x, y);
        Effect f = Effect(0, 2, -5, 4).color(0.4f, 0.4f, 0.4f).blend(Blend::Add);
        f.mesh = mesh;
        f.kind.look.more = Look::kTakesLight;
        f.kind.look.color_mix[2] = own::ParticleMix::Subtract;
        if (how >= Rests) f.kind.look.stretch = 0.5f;
        if (how == Goes) f.list[0].velocity[2] = 0.5f;
        const std::vector<uint8_t> px = w.show(with(e, {f}), 10, 0.2f);
        REQUIRE(!px.empty());
        CHECK_EQ(w.own.stats().draws - others, 2u * (how == Covered || how == Tip ? 59 : how == Goes ? 64 : 1));
        CHECK(near(at(px, 50, 48)[0], shown_as(kBehind + 0.4f, e), 3));
    }
    // It takes no more than there is.
    const std::vector<uint8_t> dark = w.show(with(e, {Effect(0, 2, -5, 4).color(9, 9, 9).blend(Blend::Subtract)}), 10, 0.2f);
    REQUIRE(!dark.empty());
    CHECK_EQ(at(dark, 50, 48)[0], 0);
    // It looks the same whatever the exposure is, and one that reflects light does not.
    own::Effects bright = e;
    bright.exposure.fixed = 4;
    Effect lit(0, 2, -5, 4);
    lit.kind.look.flags = Look::kLit;
    Effect glows(0, 2, -5, 4);
    glows.color(0.4f, 0.4f, 0.4f);
    const auto a = w.show(with(e, {glows}), 10, 0.2f), b = w.show(with(bright, {glows}), 10, 0.2f), c = w.show(with(e, {lit}), 10, 0.2f), d = w.show(with(bright, {lit}), 10, 0.2f);
    REQUIRE(!a.empty() && !b.empty() && !c.empty() && !d.empty());
    CHECK(near(at(a, 50, 48)[0], shown_as(0.4f, e), 2) && near(at(b, 50, 48)[0], at(a, 50, 48)[0], 1));
    CHECK(at(c, 50, 48)[0] > 20 && at(d, 50, 48)[0] > at(c, 50, 48)[0] + 10);
    // The time of day's colour, for those that take it.
    Effect day(0, 2, -5, 4);
    day.kind.look.flags = Look::kEffectColor;
    own::Effects evening = with(e, {day});
    auto p = std::make_shared<own::Particles>(*evening.particles);
    p->effect_color[1] = 0.25f;
    evening.particles = p;
    const std::vector<uint8_t> green = w.show(evening, 10, 0.2f);
    REQUIRE(!green.empty());
    CHECK(near(at(green, 50, 48)[1], shown_as(0.25f, e), 12) && at(green, 50, 48)[0] > at(green, 50, 48)[1] + 40);
    // The measured exposure: the first frames have none, and the later ones the last frame's.
    own::Effects measured = e;
    measured.exposure = {};
    const std::vector<uint8_t> m = w.show(with(measured, {glows}), 10, 0.2f);
    REQUIRE(!m.empty());
    CHECK(near(at(m, 50, 48)[0], shown_as(0.4f, e), 6));
}

NXTEST(spot_before_particles) {
    Rig r;
    REQUIRE(r.make());
    World w(r);
    REQUIRE(w.ok);
    // Every frame is a cut. A particle specified in display units needs the new
    // measurement before its draw, or it disappears or inherits the last exposure.
    w.cut_spot = true;
    own::Effects e = even_sky();
    e.exposure = {};
    e.exposure.by_light = e.exposure.spot = true;
    e.bloom.strength = 0;
    for (bool split : {false, true}) {
        e.exposure.bias = split ? 3.0f : -2.0f;
        const auto px = w.show(with(e, {Effect(0, 2, -5, 4).color(0.4f, 0.15f, 0.05f)}), 10, 0.2f, true, split);
        REQUIRE(!px.empty());
        CHECK(near(at(px, 50, 48)[0], shown_as(0.4f, e), 3));
        CHECK(near(at(px, 50, 48)[1], shown_as(0.15f, e), 3));
    }
}

// The log at level debug tells of the frames round a new start of the eye, and of no others.
NXTEST(the_log_tells_of_a_new_start_of_the_eye) {
    struct Hears {                            // the lines about the eye
        int start = 0, before = 0, after = 0;
        LogLevel level = log_level();
        Hears() {
            log_set_level(LogLevel::Debug);
            log_set_sink([](LogLevel, const char* line, void* me) { static_cast<Hears*>(me)->hear(line); }, this);
        }
        ~Hears() {
            log_set_sink(nullptr, nullptr);
            log_set_level(level);
        }
        void hear(std::string_view line) {
            const auto has = [&](const char* what) { return line.find(what) != line.npos; };
            start += has("eye, drawn in frame") && has("the game's mark");
            before += has("eye, measured in frame") && has("before");
            after += has("eye, measured in frame") && has("from the new start on");
        }
    };
    Rig r;
    REQUIRE(r.make());
    World w(r);
    REQUIRE(w.ok);
    w.light = std::make_shared<own::Light>();
    own::Effects e = even_sky();
    e.exposure = {};
    e.exposure.by_light = e.exposure.spot = true;
    w.frames = 12;
    const Hears hears;
    REQUIRE(!w.show(e, 10, 0.2f).empty());
    CHECK(!hears.start && !hears.before && !hears.after);
    ++e.exposure.starts;
    w.frames = 30;                            // until all that belongs to it was read back
    REQUIRE(!w.show(e, 10, 0.2f).empty());
    CHECK_EQ(hears.start, 1);
    CHECK_EQ(hears.before, 3);
    CHECK_EQ(hears.after, 9);
}

// In a very dark place, with no memory for the second picture that its fog wants: the fog still lies under what is drawn after it.
NXTEST(particles_in_a_dark_place_without_memory) {
    static int asked;
    struct Watch {
        Watch() {
            asked = 0;
            allocation_result_for_test = [](const char* name) {
                if (std::string_view(name) != "own fogged scene") return VK_SUCCESS;
                ++asked;
                return VK_ERROR_OUT_OF_DEVICE_MEMORY;
            };
        }
        ~Watch() { allocation_result_for_test = nullptr; }
    } watch;
    Rig r;
    REQUIRE(r.make());
    World w(r);
    REQUIRE(w.ok);
    own::Effects e = even_sky();
    e.sky.ramp = {{1e-3f, 1e-3f, 1e-3f}, {1e-3f, 1e-3f, 1e-3f}};
    e.exposure.fixed = 2e4f;                      // the 0.0001 of the game's light is .003 with our stand-in light
    e.fog.ramp = {{0, 0, 5e-3f}, {0, 0, 5e-3f}};
    e.fog.start = 7;                              // the wall is in it, and the particle before it
    e.fog.end = 8;
    const auto plain = w.show(e, 10, 9), px = w.show(with(e, {Effect(0, 2, -5, 12).color(0.4f, 0, 0)}), 10, 9);
    REQUIRE(!plain.empty() && !px.empty());
    CHECK_EQ(asked, 1);
    CHECK(at(plain, 50, 48)[0] < 150 && at(plain, 50, 48)[2] > at(plain, 50, 48)[0] + 20);     // a trace of the wall, which is white without the fog
    CHECK(near(at(px, 50, 48)[0], shown_as(0.4f, e), 3) && at(px, 50, 48)[2] < 20);
}

NXTEST(particles_depth) {
    Rig r;
    REQUIRE(r.make());
    World w(r);
    REQUIRE(w.ok);
    const own::Effects e = even_sky();
    const auto red = [&](const std::vector<uint8_t>& px) { return !px.empty() && at(px, 50, 48)[0] > 150 && at(px, 50, 48)[1] < 20; };
    const auto one = [&](float distance, own::ParticleTest test) {
        Effect f(0, 2, -distance, 12);
        f.color(1, 0, 0).kind.look.test = test;
        return f;
    };
    using Test = own::ParticleTest;
    CHECK(red(w.show(with(e, {one(5, Test::NearerOrSame)}), 10, 9)) && !red(w.show(with(e, {one(15, Test::NearerOrSame)}), 10, 9)));
    CHECK(!red(w.show(with(e, {one(5, Test::Farther)}), 10, 9)) && red(w.show(with(e, {one(15, Test::Farther)}), 10, 9)));
    CHECK(red(w.show(with(e, {one(5, Test::Always)}), 10, 9)) && red(w.show(with(e, {one(15, Test::Always)}), 10, 9)));
    CHECK(red(w.show(with(e, {one(5, Test::NotSame)}), 10, 9)) && red(w.show(with(e, {one(15, Test::NotSame)}), 10, 9)));
    CHECK(red(w.show(with(e, {one(5, Test::Nearer)}), 10, 9)) && !red(w.show(with(e, {one(15, Test::Nearer)}), 10, 9)));
    CHECK(!red(w.show(with(e, {one(5, Test::FartherOrSame)}), 10, 9)) && red(w.show(with(e, {one(15, Test::FartherOrSame)}), 10, 9)));
    CHECK(!red(w.show(with(e, {one(5, Test::Never)}), 10, 9)) && !red(w.show(with(e, {one(5, Test::Same)}), 10, 9)));
    CHECK(red(w.show(with(e, {one(5, Test::NearerOrSame)}), 10, 9, false)));   // the first row is the bottom
    CHECK(!red(w.show(with(e, {one(15, Test::NearerOrSame)}), 10, 9, false)));
    // The offset lets it win against what is a little nearer, and moves it when it says so.
    Effect ahead = one(11, Test::NearerOrSame);
    ahead.kind.look.offset = 2;
    CHECK(red(w.show(with(e, {ahead}), 10, 9)));
    for (const auto& [offset, there] : {std::pair{4.8f, true}, {4.95f, false}, {5.2f, false}, {9.0f, false}, {-4.0f, true}}) {   // moved behind the camera, or as good as there
        Effect f = one(5, Test::NearerOrSame);
        f.kind.look.offset = offset;
        CHECK_EQ(red(w.show(with(e, {f}), 10, 9)), there);
    }
    ahead.kind.look.flags = Look::kTowardsCamera;
    CHECK(red(w.show(with(e, {ahead}), 10, 9)));
    // One that counts as a ninth farther away than it is: 9.78 and 10.22. It is not moved by that.
    for (const auto& [distance, there] : {std::pair{8.8f, true}, {9.2f, false}}) {
        Effect f = one(distance, Test::NearerOrSame);
        CHECK(red(w.show(with(e, {f}), 10, 9)));
        f.kind.look.more = Look::kSeenFarther;
        CHECK_EQ(red(w.show(with(e, {f}), 10, 9)), there);
    }
    // An offset that counts in its own widths: 12 wide.
    for (const auto& [offset, there] : {std::pair{0.05f, false}, {0.15f, true}}) {
        Effect f = one(11, Test::NearerOrSame);
        f.kind.look.offset = offset;
        CHECK(!red(w.show(with(e, {f}), 10, 9)));
        f.kind.look.more = Look::kOffsetBySize;
        CHECK_EQ(red(w.show(with(e, {f}), 10, 9)), there);
    }
    // Soft where it meets the wall: half of it one unit before, with an edge of two.
    Effect soft = one(9, Test::NearerOrSame);
    soft.color(1, 1, 1).kind.look.flags = Look::kSoft;
    soft.kind.look.soft = 2;
    const std::vector<uint8_t> wall = w.show(e, 10, 9), half = w.show(with(e, {soft}), 10, 9), edge = [&] {
        Effect f = soft;
        f.list[0].place[2] = -9.98f;
        return w.show(with(e, {f}), 10, 9);
    }();
    REQUIRE(!wall.empty() && !half.empty() && !edge.empty());
    CHECK(at(half, 50, 48)[0] > at(wall, 50, 48)[0] + 15 && at(half, 50, 48)[0] < 240);
    CHECK(near(at(edge, 50, 48)[0], at(wall, 50, 48)[0], 5));
    // One that counts as a ninth farther away does so for that too.
    Effect farther = soft;
    farther.list[0].place[2] = -8.1f;
    farther.kind.look.more = Look::kSeenFarther;
    const std::vector<uint8_t> as_half = w.show(with(e, {farther}), 10, 9);
    REQUIRE(!as_half.empty());
    CHECK(near(at(as_half, 50, 48)[0], at(half, 50, 48)[0], 2));
    // What is seen through walls: only behind them, softly on that side, in its second colour, and under all others of its pass. Nobody is known here.
    const auto through = [&](float distance, uint32_t more) {
        Effect f = one(distance, Test::FartherOrSame);
        std::copy_n(std::array<float, 4>{0, 0, 1, 1}.data(), 4, f.emitter.color[1]);
        f.kind.look.more = Look::kThroughWalls | more;
        return f;
    };
    CHECK(red(w.show(with(e, {through(15, 0)}), 10, 9)) && !red(w.show(with(e, {through(5, 0)}), 10, 9)));
    const std::vector<uint8_t> second = w.show(with(e, {through(15, Look::kSecondColor | Look::kNotPeople)}), 10, 9);
    CHECK(!second.empty() && at(second, 50, 48)[2] > 150 && at(second, 50, 48)[0] < 20);
    Effect hidden = through(11, 0);
    hidden.color(1, 1, 1).kind.look.flags = Look::kSoft;
    hidden.kind.look.soft = 2;
    const std::vector<uint8_t> partly = w.show(with(e, {hidden}), 10, 9);
    CHECK(!partly.empty() && at(partly, 50, 48)[0] > at(wall, 50, 48)[0] + 15 && at(partly, 50, 48)[0] < 240);
    const Effect green = one(15, Test::Always).color(0, 1, 0);
    CHECK(red(w.show(with(e, {green, one(12, Test::Always)}), 10, 9)) && !red(w.show(with(e, {green, through(12, 0)}), 10, 9)));
    // The effect that is nearer is on top in whatever order they come.
    const Effect far_one = Effect(0, 2, -7, 8).color(0, 1, 0), near_one = Effect(0, 2, -4, 8).color(1, 0, 0);
    CHECK(red(w.show(with(e, {far_one, near_one}), 10, 0.2f)) && red(w.show(with(e, {near_one, far_one}), 10, 0.2f)));
    // Fades: too near, far away, and along the edge of a plane.
    const auto brightness = [&](const Effect& f) {
        const std::vector<uint8_t> px = w.show(with(e, {f}), 10, 0.2f);
        return px.empty() ? -1 : int(at(px, 50, 48)[1]);
    };
    const int behind = brightness(Effect(0, 2, 5, 4));     // it is behind the camera
    CHECK(near(behind, shown_as(kBehind, e), 2));
    Effect fade = Effect(0, 2, -5, 4).color(0, 0, 0);
    fade.kind.look.flags = Look::kNearFade;
    fade.kind.look.near_fade[0] = 6;
    fade.kind.look.near_fade[1] = 8;
    CHECK(near(brightness(fade), static_cast<float>(behind), 1));
    fade.kind.look.near_fade[0] = 1;
    fade.kind.look.near_fade[1] = 2;
    CHECK(brightness(fade) < 3);
    fade.kind.look.flags = Look::kFarFade;
    fade.kind.look.far_fade[0] = 1;
    fade.kind.look.far_fade[1] = 2;
    CHECK(near(brightness(fade), static_cast<float>(behind), 1));
    fade.kind.look.flags = Look::kAngleFade;
    fade.kind.look.angle_fade[0] = 0.2f;
    fade.kind.look.angle_fade[1] = 0.5f;
    CHECK(brightness(fade) < 3);
}

// The exposure begins to be measured in another way: in that frame it is not known yet, and the effects are there all the same.
NXTEST(particles_while_the_exposure_begins) {
    Rig r;
    REQUIRE(r.make());
    own::Effects e = even_sky();
    own::ParticlePass pass = own::ParticlePass::Normal;
    const auto red = [&](World& w) {
        Effect f = Effect(0, 2, -5, 8).color(1, 0, 0);
        f.emitter.pass = pass;
        const std::vector<uint8_t> px = w.show(with(e, {f}), 10, 0.05f);
        return !px.empty() && at(px, 50, 48)[0] > 100 && at(px, 50, 48)[1] < 60;
    };
    {
        World w(r);
        REQUIRE(w.ok);
        w.frames = 1;
        for (const float before : {1.0f, 64.0f, 1.0f / 64}) {       // whatever it was
            e.exposure.automatic = false;
            e.exposure.fixed = before;
            CHECK(red(w));
            e.exposure.automatic = true;
            CHECK(red(w));
            CHECK(red(w));
            ++e.view;                                               // another place, where the measure starts anew
            CHECK(red(w));
        }
    }
    for (const auto p : {own::ParticlePass::Normal, own::ParticlePass::Late, own::ParticlePass::Cursor}) {
        World w(r);                                                 // the first picture of all
        REQUIRE(w.ok);
        w.frames = 1;
        pass = p;
        CHECK(red(w));
    }
}

// Hot air bends smoke that belongs to the scene together with it, so none of it is missing beside an edge that moves. What is drawn later stays where it is.
NXTEST(hot_air_and_smoke) {
    Rig r;
    REQUIRE(r.make());
    World w(r);
    REQUIRE(w.ok);
    for (const bool contrast : {false, true}) {            // with it the fog needs a second picture for itself
        own::Effects cool = even_sky();
        if (contrast) {
            cool.exposure.automatic = true;
            cool.exposure.bright_contrast = 1.2f;
        }
        own::Effects hot = cool;
        hot.haze.amount = 0.1f;
        hot.haze.start = 5;
        hot.haze.range = 10;
        const auto red = [&](const own::Effects& e, own::ParticlePass pass) {
            Effect smoke = Effect(0, 2, -7, 5).color(1, 0, 0);
            smoke.emitter.pass = pass;
            const std::vector<uint8_t> px = w.show(with(e, {smoke}), 200, 10);
            std::vector<bool> is(kW * kH);
            for (uint32_t i = 0; i < kW * kH && !px.empty(); ++i) is[i] = px[i * 4] > 2 * px[i * 4 + 1] + 20;
            return is;
        };
        const auto moved = [](const std::vector<bool>& a, const std::vector<bool>& b) {
            int n = 0;
            for (size_t i = 0; i < a.size(); ++i) n += a[i] != b[i];
            return n;
        };
        using Pass = own::ParticlePass;
        const std::vector<bool> early = red(cool, Pass::Early), normal = red(cool, Pass::Normal);
        CHECK(std::count(early.begin(), early.end(), true) > 200 && moved(early, normal) == 0);
        CHECK(moved(early, red(hot, Pass::Early)) > 20);
        CHECK_EQ(moved(normal, red(hot, Pass::Normal)), 0);
    }
}

NXTEST(particles_order) {
    Rig r;
    REQUIRE(r.make());
    World w(r);
    REQUIRE(w.ok);
    const own::Effects e = even_sky();
    enum Seen { kNothing, kRed, kGreen };
    const auto top = [&](std::initializer_list<Effect> effects, float wall = 0.2f) {
        const std::vector<uint8_t> px = w.show(with(e, effects), 10, wall);
        if (px.empty()) return kNothing;
        const uint8_t* p = at(px, 50, 48);
        return p[0] > 150 && p[1] < 60 ? kRed : p[1] > 150 && p[0] < 60 ? kGreen : kNothing;
    };
    const Effect near_one = Effect(0, 2, -4, 8).color(1, 0, 0), far_one = Effect(0, 2, -7, 8).color(0, 1, 0);
    // The priority goes before the distance, and the pass before both.
    Effect last = far_one, first = near_one;
    CHECK(top({last, first}) == kRed);
    last.set.priority = 100;                           // drawn after those with more
    CHECK(top({last, first}) == kGreen && top({first, last}) == kGreen);
    first.emitter.pass = own::ParticlePass::Cursor;
    CHECK(top({last, first}) == kRed);
    last.emitter.pass = own::ParticlePass::Late;
    CHECK(top({first, last}) == kGreen);
    last.emitter.pass = own::ParticlePass::Early;
    CHECK(top({first, last}) == kRed);
    // Those of one effect come as they are listed, wherever their particles are.
    Effect one = near_one, two = far_one;
    for (Effect* f : {&one, &two}) f->set.place[2] = -5;
    CHECK(top({one, two}) == kGreen && top({two, one}) == kRed);
    // One that writes depth hides what comes later and is farther away, and nothing that is nearer.
    one.kind.writes_depth = true;
    CHECK(top({one, two}) == kRed);
    one.list[0].place[2] = -8;
    CHECK(top({one, two}) == kGreen);
    one.list[0].place[2] = -4;
    two.kind.look.test = own::ParticleTest::Always;
    CHECK(top({one, two}) == kGreen);
    // The next frame starts with the scene's depth again.
    CHECK(top({two}) == kGreen && top({far_one}) == kGreen);
    // The particles of one: the young are red, the old are green.
    const auto both = [&](own::ParticleOrder order, bool young_near, bool young_first, bool writes = false, own::ParticleTest test = own::ParticleTest::NearerOrSame) {
        Effect f(0, 2, -4, 8);
        f.add(0, 2, -7, 8);
        const float old_one = -4.9f, young = 4.9f;
        for (int i = 0; i < 2; ++i) {
            f.list[i].place[2] = (i == 0) == (young_first == young_near) ? -4.0f : -7.0f;
            f.list[i].born = (i == 0) == young_first ? young : old_one;
        }
        f.kind.order = order;
        f.kind.writes_depth = writes;
        f.kind.look.test = test;
        f.kind.look.keys[0] = 2;
        f.kind.look.color[0][0][0] = f.kind.look.color[0][1][1] = f.kind.look.color[0][1][3] = 1;
        return top({f});
    };
    using Order = own::ParticleOrder;
    for (const bool a : {false, true})
        for (const bool b : {false, true}) {
            CHECK(both(Order::AsTheyAre, a, b) == (b ? kGreen : kRed));
            CHECK(both(Order::NewestFirst, a, b) == kGreen);
            CHECK(both(Order::OldestFirst, a, b) == kRed);
            CHECK(both(Order::FarthestFirst, a, b) == (a ? kRed : kGreen));
            CHECK(both(Order::OldestFirst, a, b, true) == (a ? kRed : kGreen));
            CHECK(both(Order::FarthestFirst, a, b, true) == (a ? kRed : kGreen));
            CHECK(both(Order::FarthestFirst, a, b, true, own::ParticleTest::Always) == (a ? kGreen : kRed));   // the nearest is the first
        }
}

namespace {
// Paints the whole picture as a mark, when it is told to.
struct Mark final : own::Part {
    const bool& on;
    const float depth;                                                          // written there. Below 0: not
    explicit Mark(const bool& o, float d = -1) : on(o), depth(d) {}
    const char* name() const override { return "mark"; }
    bool init(const own::Shared&) override { return true; }
    void shutdown() override {}
    bool wants(own::Stage s, const own::Context&) const override { return on && s == own::Stage::Marks; }
    void draw(own::Context& c, own::Stage s) override {
        if (s != own::Stage::Marks) return;
        VkClearAttachment a[2] = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, {}}, {VK_IMAGE_ASPECT_DEPTH_BIT, 0, {}}};
        a[0].clearValue.color = {{0, 0, 1, 1}};
        a[1].clearValue.depthStencil.depth = depth;
        const VkClearRect all = {c.area, 0, 1};
        vkCmdClearAttachments(c.cb, depth < 0 ? 1 : 2, a, 1, &all);
    }
};
}  // namespace

// An effect of the first pass lies under what hides ground and under the marks, one of the second pass over both.
NXTEST(particles_early) {
    Rig r;
    REQUIRE(r.make());
    bool marked = false;
    World w(r, std::make_unique<Mark>(marked));
    REQUIRE(w.ok);
    const own::Effects e = even_sky();
    static VkImageView white;
    static VkSampler sampler;
    VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sampler = own::make_sampler(r.dev->device(), si);
    REQUIRE(sampler != VK_NULL_HANDLE);
    white = r.paint([](uint32_t, uint32_t) { return Rgb{1, 1, 1}; }, 8, 8).view;
    w.texture = [](uint64_t handle) { return handle == 7 ? own::Picture{white, sampler, 1} : own::Picture{}; };
    auto cover = std::make_shared<own::Sight>();  // black, a fifth of what is under it is left
    cover->battle = std::make_shared<own::SightBattle>();
    cover->owner = 1;
    cover->pattern = 7;
    cover->scale = 1;
    cover->opacity = 0.8f;
    cover->cell = 1;
    cover->high = 100;
    cover->weight = 1;
    cover->covered.fill(255);
    using Pass = own::ParticlePass;
    const auto grey = [](float x, Pass pass) {
        Effect f(x, 2, -5, 2);
        f.color(0.5f, 0.5f, 0.5f).emitter.pass = pass;
        return f;
    };
    // The early one is at the left, the other one at the right, the wall fills the picture behind them.
    struct Two { std::array<int, 3> early, normal; };
    const auto show = [&](std::initializer_list<Effect> effects) {
        const std::vector<uint8_t> px = w.show(with(e, effects), 10, 12);
        Two t = {{-1, -1, -1}, {-1, -1, -1}};
        for (int i = 0; i < 3 && !px.empty(); ++i) t.early[i] = at(px, 45, 48)[i], t.normal[i] = at(px, 83, 48)[i];
        return t;
    };
    const auto is = [&](const std::array<int, 3>& c, float v) { return near(c[0], shown_as(v, e), 2) && near(c[1], shown_as(v, e), 2) && near(c[2], shown_as(v, e), 2); };
    const Effect early = grey(-1.5f, Pass::Early), normal = grey(1.5f, Pass::Normal);
    const Two wall = show({}), open = show({normal, early});
    CHECK(is(open.early, 0.5f) && is(open.normal, 0.5f) && !is(wall.early, 0.5f));
    w.sight = cover;
    const Two hidden = show({}), covered = show({normal, early});
    CHECK(hidden.early[1] < wall.early[1] - 20 && hidden.early[1] >= 0);
    CHECK(is(covered.early, 0.1f) && is(covered.normal, 0.5f));
    marked = true;
    const Two mark_on_cover = show({normal, early});
    w.sight = nullptr;
    const Two mark = show({normal, early}), only_mark = show({});
    CHECK(only_mark.early[2] > 150 && only_mark.early[0] < 60);
    CHECK(mark.early == only_mark.early && is(mark.normal, 0.5f) && mark_on_cover.early == only_mark.early && is(mark_on_cover.normal, 0.5f));
    marked = false;
    // The picture that a bending one shows is the same for both passes: without cover, mark and other effects.
    const auto bend = [](Pass pass) {
        Effect f(0, 2, -4, 8);
        f.kind.look.flags = Look::kBend;
        f.emitter.pass = pass;
        return f;
    };
    w.sight = cover;
    marked = true;
    const Two through = show({early, bend(Pass::Normal)});
    marked = false;
    const Two under = show({bend(Pass::Early)});
    CHECK(near(through.early[1], static_cast<float>(wall.early[1])) && near(through.normal[1], static_cast<float>(wall.normal[1])));
    CHECK(near(under.early[1], static_cast<float>(hidden.early[1])) && near(under.normal[1], static_cast<float>(hidden.normal[1])));
    w.sight = nullptr;
    // What an early one writes into the depth hides the others behind it, in that frame alone.
    Effect front = grey(-1.5f, Pass::Early), behind = grey(-1.5f, Pass::Normal);
    behind.list[0].place[2] = -5.5f;
    behind.color(0, 0, 0);
    CHECK(show({front, behind}).early[1] < 30);
    front.kind.writes_depth = true;
    CHECK(is(show({front, behind}).early, 0.5f));
    CHECK(show({behind}).early[1] < 30);
    behind.kind.writes_depth = true;
    CHECK(is(show({front, behind}).early, 0.5f));
    for (const bool writes : {true, false}) {          // also the arrows of the cursor, with something in the air in between or without
        Effect arrow = behind;
        arrow.emitter.pass = Pass::Cursor;
        arrow.kind.writes_depth = writes;
        CHECK(is(show({front, arrow}).early, 0.5f) && is(show({front, normal, arrow}).early, 0.5f));
    }
    r.dev->wait_idle();
    w.own.shutdown();
    own::drop(r.dev->device(), sampler);
}

// There is no memory for a picture that an effect needs: the effect is missing, nobody asks in each frame, and it comes back by itself.
NXTEST(pictures_come_back) {
    static std::string_view none;
    static int asked = 0;
    struct Planted {
        Planted() {
            allocation_result_for_test = [](const char* name) {
                if (none != name) return VK_SUCCESS;
                ++asked;
                return VK_ERROR_OUT_OF_DEVICE_MEMORY;
            };
        }
        ~Planted() { allocation_result_for_test = nullptr; }
    } const planted;
    own::Effects glow = even_sky(), soft = even_sky(), contrast = even_sky();
    glow.bloom.strength = 1;
    glow.bloom.threshold = 0.05f;
    soft.soft_glow.amount = 0.5f;
    contrast.exposure.bright_contrast = 0.3f;
    contrast.exposure.automatic = true;                    // without it there is no local contrast. Slope 0: one exposure, whatever is seen
    contrast.exposure.slope = 0;
    contrast.exposure.bias = std::log2(200.0f / 4) + 3;   // the sky, 200, lies two stops above the middle
    Effect late = Effect(0, 2, -5, 4).color(0.4f, 0.4f, 0.4f, 0.5f);
    late.emitter.pass = own::ParticlePass::Late;
    own::Effects fog = even_sky();
    fog.fog.ramp = {{0, 0, 480}, {0, 0, 480}};
    fog.fog.end = 20;
    fog.fog.saturation = 0.5f;                             // else it is blended onto the scene and needs no second picture
    fog = with(fog, {Effect(0, 2, -5, 4).color(0.9f, 0.1f, 0.1f, 0.9f)});   // with fog on the scene but not on the effect
    // The last: the local contrast needs that picture too, and without it the last step lays it on.
    const struct { const char* name; own::Effects e; bool same = false; } cases[] = {{"own bloom", glow}, {"own soft glow", soft}, {"own contrast grid", contrast}, {"own late effects", with(even_sky(), {late})},
                                                                   {"own fogged scene", fog}, {"own fogged scene", contrast, true}};
    for (const auto& c : cases) {
        none = "-";
        std::vector<uint8_t> right;
        for (const bool lacks : {false, true}) {
            Rig r;
            REQUIRE(r.make());
            World w(r);
            REQUIRE(w.ok);
            w.frames = 12;
            if (lacks) none = c.name;
            asked = 0;
            std::vector<uint8_t> px = w.show(c.e, 10, 0.2f);
            REQUIRE(!px.empty());
            if (!lacks) { right = px; continue; }
            if (c.same) CHECK_MSG(apart(px, right) <= 1, c.name);
            else CHECK_MSG(px != right, c.name);
            CHECK_EQ(asked, 1);
            none = "-";
            w.frames = 300;
            px = w.show(c.e, 10, 0.2f);
            CHECK_MSG(px == right, c.name);
        }
    }
}

// The last of the three pictures of the late effects finds no memory: the other two do not stay without it.
NXTEST(late_effects_without_their_last_picture) {
    static std::string_view none;
    struct Planted {
        Planted() { allocation_result_for_test = [](const char* name) { return none == name ? VK_ERROR_OUT_OF_DEVICE_MEMORY : VK_SUCCESS; }; }
        ~Planted() { allocation_result_for_test = nullptr; }
    } const planted;
    Effect late = Effect(0, 2, -5, 4).color(0.4f, 0.4f, 0.4f, 0.5f);
    late.emitter.pass = own::ParticlePass::Late;
    const own::Effects e = with(even_sky(), {late});
    uint64_t kept[2] = {};
    for (const bool last : {false, true}) {               // against the same without the first of them
        none = last ? "own picture with late effects" : "own late effects";
        Rig r;
        REQUIRE(r.make());
        World w(r);
        REQUIRE(w.ok);
        w.frames = 12;
        REQUIRE(!w.show(e, 10, 0.2f).empty());
        r.dev->wait_idle();
        kept[last] = r.dev->memory_stats().bytes;
    }
    CHECK_EQ(kept[1], kept[0]);
}

// One of the three pipelines of the local contrast finds no memory while a thread still makes another one. The next try does not take away what that one uses.
NXTEST(local_contrast_in_two_pieces) {
    static std::atomic<bool> held, poor;
    own::Effects e = even_sky();
    e.exposure.bright_contrast = 0.3f;
    e.exposure.automatic = true;
    e.exposure.slope = 0;
    e.exposure.bias = std::log2(200.0f / 4) + 3;
    std::vector<uint8_t> right;
    for (const bool lacks : {false, true}) {
        Rig r;
        REQUIRE(r.make());
        World w(r);
        REQUIRE(w.ok);
        struct Planted {                         // after the world: its end waits for the threads, and this lets them go
            Planted() {
                own::pipeline_result_for_test = [](const char* name) {
                    if (!poor && !std::strcmp(name, "local contrast")) held = false;   // tried again: the other half was in work until now
                    while (held && !std::strcmp(name, "local contrast, blur") && !own::pipelines_stopped()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
                    return poor && !std::strcmp(name, "local contrast") ? VK_ERROR_OUT_OF_DEVICE_MEMORY : VK_SUCCESS;
                };
            }
            ~Planted() {
                held = poor = false;
                own::end_orders();
                own::pipeline_result_for_test = nullptr;
            }
        } const planted;
        held = poor = lacks;
        w.frames = 12;
        if (!lacks) {
            right = w.show(e, 10, 0.2f);
            continue;
        }
        REQUIRE(own::start_orders(2));
        w.own.ahead();
        const auto t0 = std::chrono::steady_clock::now();     // until only the held one is open: the other half has been refused by then
        while (own::order_counts().open > 1 && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(100)) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        CHECK_EQ(own::order_counts().open, 1u);
        const auto shown = [&] {
            std::vector<uint8_t> px;
            for (int i = 0; i < 200 && (px = w.show(e, 10, 0.2f)).empty(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(20));
            return px;
        };
        std::vector<uint8_t> px = shown();
        REQUIRE(!px.empty());
        CHECK(px != right);
        CHECK(own::order_counts().open > 0);     // the held one
        poor = false;
        w.frames = 301;
        (void)w.show(e, 10, 0.2f);               // in between it is tried again
        w.frames = 12;
        for (int i = 0; i < 200 && px != right; ++i) px = shown();
        CHECK(px == right);
    }
}

// New meshes behind those that a frame in flight reads: no atom of the memory that is flushed holds both, and as little as possible is left out.
NXTEST(particle_meshes_apart) {
    constexpr uint64_t kSize = sizeof(own::ParticleMesh::Vertex);
    static_assert(own::after_those_read(0, kSize) == 0);
    for (uint32_t read = 1; read < 600; ++read) {
        const uint64_t next = own::after_those_read(read, kSize);
        CHECK(next >= read);
        for (uint64_t atom = 1; atom <= own::kLargestAtom; atom *= 2) CHECK((read * kSize - 1) / atom < next * kSize / atom);
        CHECK(next * kSize < read * kSize + own::kLargestAtom + kSize);
    }
}

// No memory for the shapes at first: when a mesh comes and there is some, the square has its place before it again, and both are drawn.
NXTEST(particle_square_comes_first) {
    static bool refuse;
    struct Planted {
        Planted() { allocation_result_for_test = [](const char* name) { return refuse && std::string_view(name) == "own particle meshes" ? VK_ERROR_OUT_OF_DEVICE_MEMORY : VK_SUCCESS; }; }
        ~Planted() { allocation_result_for_test = nullptr; }
    } const planted;
    const own::Effects e = even_sky();
    const Effect square = Effect(-1.5f, 2, -5, 1).color(0, 0, 0);
    Effect shape = Effect(1.5f, 2, -5, 1).color(0, 0, 0);
    shape.mesh = std::make_shared<own::ParticleMesh>();
    shape.mesh->radius = 0.9f;
    for (const auto& [x, y] : {std::pair{-0.5f, -0.5f}, {0.5f, -0.5f}, {0.5f, 0.5f}, {-0.5f, -0.5f}, {0.5f, 0.5f}, {-0.5f, 0.5f}})
        shape.mesh->triangles.push_back({{x, y, 0}, {0, 0, 1}, {0, 0}, {255, 255, 255, 255}});
    std::vector<uint8_t> none, alone, both[2];
    for (const bool lacks : {false, true}) {
        Rig r;
        REQUIRE(r.make());
        World w(r);
        REQUIRE(w.ok);
        refuse = lacks;
        const std::vector<uint8_t> first = w.show(with(e, {square}), 10, 0.2f);
        refuse = false;
        REQUIRE(!first.empty());
        if (lacks) CHECK(first == none && first != alone);   // it was refused
        else alone = first;
        both[lacks] = w.show(with(e, {square, shape}), 10, 0.2f);
        REQUIRE(!both[lacks].empty());
        if (!lacks) none = w.show(e, 10, 0.2f);
    }
    int dark[2] = {};
    for (int y = 0; y < 96; ++y)
        for (int x = 0; x < 128; ++x) dark[x > 63] += at(both[0], x, y)[1] + 50 < at(none, x, y)[1];
    CHECK(dark[0] > 100 && dark[1] > 100);
    CHECK(both[1] == both[0]);
}

// Those that come after everything else, on a smaller picture of their own that is laid over the finished one.
NXTEST(particles_over_the_picture) {
    Rig r;
    REQUIRE(r.make());
    World w(r);
    REQUIRE(w.ok);
    const own::Effects e = even_sky();
    const auto late = [](Effect f) {
        f.emitter.pass = own::ParticlePass::Late;
        return f;
    };
    const std::vector<uint8_t> none = w.show(e, 10, 0.2f);
    REQUIRE(!none.empty());
    const struct { Blend blend; float value; } modes[] = {{Blend::Over, kBehind * 0.5f + 0.2f}, {Blend::Add, kBehind + 0.2f}, {Blend::Subtract, kBehind * 0.75f - 0.2f},
                                                         {Blend::Screen, kBehind * 0.6f + 0.4f}, {Blend::Whole, kBehind * 0.5f + 0.4f}};
    for (const auto& m : modes) {
        const std::vector<uint8_t> px = w.show(with(e, {late(Effect(0, 2, -5, 4).color(0.4f, 0.4f, 0.4f, 0.5f).blend(m.blend))}), 10, 0.2f);
        REQUIRE(!px.empty());
        CHECK(near(at(px, 50, 48)[0], shown_as(m.value, e), 3));
        for (int i = 0; i < 3; ++i) CHECK_EQ(at(px, 20, 48)[i], at(none, 20, 48)[i]);
    }
    Effect solid = late(Effect(0, 2, -5, 4).color(0.4f, 0.4f, 0.4f, 0.5f));
    solid.kind.look.flags = Look::kSolid;
    const std::vector<uint8_t> whole = w.show(with(e, {solid}), 10, 0.2f);
    REQUIRE(!whole.empty());
    CHECK(near(at(whole, 50, 48)[0], shown_as(0.4f, e), 3));
    // It is where the others are, whichever way up the picture is.
    for (const bool top_first : {true, false}) {
        const Effect spot = Effect(1.5f, 3.5f, -5, 1).color(0, 0, 0);
        const std::vector<uint8_t> a = w.show(with(e, {spot}), 10, 0.2f, top_first), b = w.show(with(e, {late(spot)}), 10, 0.2f, top_first);
        REQUIRE(!a.empty() && !b.empty());
        int differ = 0, dark = 0;
        for (int y = 0; y < 96; ++y)
            for (int x = 0; x < 128; ++x) {
                dark += at(a, x, y)[1] < 10;
                differ += (at(a, x, y)[1] < 10) != (at(b, x, y)[1] < 10);
            }
        CHECK(dark > 100 && differ <= 60);             // its edge is softer: at most the pixels around it
    }
    // The wall at 10 hides it, and it fades before that.
    Effect behind = late(Effect(0, 2, -15, 12).color(0, 0, 0));
    const std::vector<uint8_t> wall = w.show(e, 10, 9), hidden = w.show(with(e, {behind}), 10, 9);
    behind.list[0].place[2] = -9;
    behind.kind.look.flags = Look::kSoft;
    behind.kind.look.soft = 2;
    const std::vector<uint8_t> half = w.show(with(e, {behind}), 10, 9);
    REQUIRE(!wall.empty() && !hidden.empty() && !half.empty());
    CHECK(near(at(hidden, 50, 48)[0], at(wall, 50, 48)[0], 1));
    CHECK(at(half, 50, 48)[0] < at(wall, 50, 48)[0] - 5 && at(half, 50, 48)[0] > 5);
    // The arrows of the cursor hide each other, and the scene's depth stays as it is.
    Effect arrow = Effect(0, 2, -4, 8).color(1, 0, 0), below = Effect(0, 2, -7, 8).color(0, 1, 0);
    for (Effect* f : {&arrow, &below}) {
        f->emitter.pass = own::ParticlePass::Cursor;
        f->set.place[2] = -5;
    }
    arrow.kind.writes_depth = true;
    Effect after = late(Effect(0, 2, -6, 2).color(0, 0, 1));
    const std::vector<uint8_t> two = w.show(with(e, {arrow, below}), 10, 0.2f), three = w.show(with(e, {arrow, below, after}), 10, 0.2f);
    REQUIRE(!two.empty() && !three.empty());
    CHECK(at(two, 50, 48)[0] > 150 && at(two, 50, 48)[1] < 20);
    CHECK(at(three, 64, 48)[2] > 150 && at(three, 64, 48)[0] < 20);
    // A leaf in the air that writes its depth hides an arrow behind it, whether the arrow writes too or not. The next frame starts anew.
    enum Seen { kNothing, kLeaf, kArrow };
    const auto top = [&](std::initializer_list<Effect> effects) {
        const std::vector<uint8_t> px = w.show(with(e, effects), 10, 0.2f);
        if (px.empty()) return kNothing;
        const uint8_t* p = at(px, 50, 48);
        return p[0] > 150 && p[1] < 60 ? kLeaf : p[1] > 150 && p[0] < 60 ? kArrow : kNothing;
    };
    for (const bool writes : {false, true})
        for (const float far : {-3.0f, -7.0f}) {
            Effect leaf = Effect(0, 2, -5, 8).color(1, 0, 0), pointer = Effect(0, 2, far, 8).color(0, 1, 0);
            leaf.kind.writes_depth = true;
            pointer.kind.writes_depth = writes;
            pointer.emitter.pass = own::ParticlePass::Cursor;
            CHECK(top({leaf, pointer}) == (far < -5 ? kLeaf : kArrow));
            CHECK(top({pointer}) == kArrow);
            leaf.kind.writes_depth = false;
            CHECK(top({leaf, pointer}) == kArrow);
        }
}

NXTEST(particles_switches) {
    Rig r;
    REQUIRE(r.make());
    World w(r);
    REQUIRE(w.ok);
    const own::Effects e = even_sky();
    const auto covered = [&](const Effect& f, float wall = 0.2f) {   // how much of what is behind a black one it hides
        const std::vector<uint8_t> px = w.show(with(e, {f}), 10, wall), none = w.show(e, 10, wall);
        if (px.empty() || none.empty()) return -1;
        return 100 - 100 * at(px, 50, 48)[1] / std::max<int>(at(none, 50, 48)[1], 1);
    };
    const auto by = [&](float alpha) { return 100 - 100 * shown_as(kBehind * (1 - alpha), e) / shown_as(kBehind, e); };
    // The alpha, out of the texture's (none: 1) and the particle's two.
    using Alpha = own::ParticleAlpha;
    const struct { Alpha from; float first, second, alpha; } kinds[] = {{Alpha::First, 0.5f, 0.2f, 0.5f}, {Alpha::Both, 0.8f, 0.5f, 0.4f}, {Alpha::Sum, 0.25f, 0.2f, 0.5f},
                                                                        {Alpha::Over, 0.5f, 0.6f, 0.3f}, {Alpha::OverSharply, 0.9f, 0.5f, 0.2f}, {Alpha::OverSharply, 0.2f, 0.5f, 0.5f},
                                                                        {Alpha::First, 3, 1, 1}};
    for (const auto& k : kinds)
        for (const float fade : {1.0f, 0.5f}) {        // the emitter's comes after all
            Effect f = Effect(0, 2, -5, 4).color(0, 0, 0, k.first);
            f.emitter.color[1][3] = k.second;
            f.emitter.fade = fade;
            f.kind.look.alpha_from = k.from;
            CHECK(near(covered(f), by(k.alpha * fade), 2));
        }
    // How wide and high a square is around the middle, in pixels: 1 at a distance of 5 is 12.8 across and 9.6 up.
    const auto seen = [&](const Effect& f, int across, int up) {
        const std::vector<uint8_t> px = w.show(with(e, {f}), 10, 0.2f);
        return !px.empty() && at(px, 64 - across, 48 - up)[1] < 5 && at(px, 64 + across, 48 + up)[1] < 5;
    };
    Effect flies = Effect(0, 2, -5, 0.5f).color(0, 0, 0);
    flies.list[0].velocity[0] = 2;
    CHECK(seen(flies, 1, 1) && !seen(flies, 12, 0));
    flies.kind.look.stretch = 1;                       // each corner by 2 times the cosine of 45 degrees
    CHECK(seen(flies, 18, 0) && !seen(flies, 24, 0) && !seen(flies, 0, 8));
    flies.kind.moves = true;                           // it went 10 in its 5, and as much of its way counts
    flies.list[0].place[0] = -10;
    CHECK(seen(flies, 18, 0) && !seen(flies, 24, 0) && !seen(flies, 0, 8));
    flies.emitter.step = 0.5f;
    flies.list[0].place[0] = -11;
    CHECK(seen(flies, 18, 0) && !seen(flies, 24, 0) && !seen(flies, 0, 8));
    Effect sized = Effect(0, 2, -5, 2).color(0, 0, 0);
    CHECK(seen(sized, 11, 8) && !seen(sized, 15, 0) && !seen(sized, 0, 11));
    sized.kind.look.offset = 2;
    sized.kind.look.flags = Look::kTowardsCamera;
    CHECK(seen(sized, 19, 14));
    sized.kind.look.flags = Look::kTowardsCamera | Look::kSameSize;
    CHECK(seen(sized, 11, 8) && !seen(sized, 15, 0));
    Effect drawn_out = sized;                          // only its own size is smaller there, not its way: 0.6 and 1.4 to each side, 3 away
    drawn_out.list[0].velocity[0] = 2;
    drawn_out.kind.look.stretch = 1;
    CHECK(seen(drawn_out, 37, 0) && !seen(drawn_out, 48, 0) && !seen(drawn_out, 0, 14));
    sized.kind.look.offset = 0;
    sized.kind.look.flags = Look::kSmallNear;
    sized.kind.look.size_at[0] = 10;
    CHECK(seen(sized, 5, 3) && !seen(sized, 8, 0));
    sized.kind.look.flags = Look::kLargeFar;
    sized.kind.look.size_at[1] = 2.5f;
    CHECK(seen(sized, 23, 17) && !seen(sized, 28, 0));
    Effect far_drawn = sized;                          // twice as large, and drawn out by twice as much
    far_drawn.list[0].velocity[0] = 1;
    far_drawn.kind.look.stretch = 1;
    CHECK(seen(far_drawn, 41, 17) && !seen(far_drawn, 47, 0));
    far_drawn.kind.look.size_at[1] = 0.25f;            // twenty times: it reaches into the picture from far beside it
    std::fill_n(far_drawn.list[0].size, 3, 0.01f);
    far_drawn.list[0].place[0] = 14;
    CHECK(seen(far_drawn, 30, 0));
    sized.kind.look.flags = Look::kSmallNear | Look::kLargeFar;   // the first up to its distance, then the second
    CHECK(seen(sized, 5, 3) && !seen(sized, 8, 0));
    sized.kind.look.size_at[0] = 4;
    CHECK(seen(sized, 23, 17));
    // The order of the turns: 4 wide and 1 high, a quarter about z and 60 degrees about another.
    const auto high = [&](own::ParticleTurn turn, float x, float y) {
        Effect f = Effect(0, 2, -5, 1).color(0, 0, 0);
        f.list[0].size[0] = 4;
        f.list[0].turn[0] = x;
        f.list[0].turn[1] = y;
        f.list[0].turn[2] = 1.5708f;
        f.kind.look.turn = turn;
        return seen(f, 0, 17);
    };
    using Turn = own::ParticleTurn;
    CHECK(!high(Turn::Zxy, 1.0472f, 0) && high(Turn::Xyz, 1.0472f, 0));
    CHECK(high(Turn::Zxy, 0, 1.0472f) && !high(Turn::Yzx, 0, 1.0472f));
    // What the scene and the camera do to it. The wall is at 10.
    Effect glow = Effect(0, 2, -9.5f, 8).color(0, 0, 0);
    glow.kind.look.flags = Look::kCornerSoft;
    glow.kind.look.corner_soft[1] = 0.01f;
    CHECK(near(covered(glow, 9), by(0.5f), 4));
    glow.list[0].place[2] = -8;
    CHECK(covered(glow, 9) > 97);
    // It looks at the place where it is, up and across: behind a wall that is higher than the camera, and as far below it, where there is none.
    const float low[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0.1f, 0, 0, -1, 0};
    w.camera = low;
    Effect corner = Effect(-1.5f, 2, -12, 1).color(0, 0, 0);
    corner.kind.look.flags = Look::kCornerSoft;
    corner.kind.look.corner_soft[1] = 0.01f;
    corner.kind.look.test = own::ParticleTest::Always;
    Effect under = corner;
    under.list[0].place[1] = -2;
    for (const bool top_first : {true, false})
        for (const bool split : {false, true}) {
            const std::vector<uint8_t> px = w.show(with(e, {corner, under}), 10, 2, top_first, split), none = w.show(e, 10, 2, top_first, split);
            REQUIRE(!px.empty() && !none.empty());
            const int high = top_first ? 40 : 55;
            CHECK(near(at(px, 56, high)[1], at(none, 56, high)[1], 1) && at(px, 56, 95 - high)[1] < 5);
        }
    w.camera = nullptr;
    Effect flat = Effect(0, 2, -9.7f, 8).color(0, 0, 0);
    flat.kind.look.flags = Look::kFlat;
    flat.kind.look.gap = 0.5f;
    CHECK(covered(flat, 9) > 97);
    flat.list[0].place[2] = -9;
    CHECK(near(covered(flat, 9), 0, 1));
    Effect ring = Effect(0, 0, 0, 8).color(0, 0, 0);
    ring.kind.look.flags = Look::kCornerAngleFade;
    ring.kind.look.angle_fade[0] = 0.2f;
    ring.kind.look.angle_fade[1] = 0.5f;
    ring.kind.look.facing = own::ParticleFacing::PlaneXY;
    const auto turned = [&](float c, float s) {
        ring.emitter.axes = {c, 0, s, 0, 0, 1, 0, 2, -s, 0, c, -5};
        return covered(ring);
    };
    CHECK(turned(1, 0) > 97 && turned(0.1f, 0.995f) < 5);
    ring.kind.look.flags = 0;
    CHECK(turned(0.1f, 0.995f) > 97);
    // The shape's own colour is a factor of all of it.
    Effect shape = Effect(0, 2, -5, 1);
    shape.mesh = std::make_shared<own::ParticleMesh>();
    for (const auto& p : {std::array<float, 2>{-3, -3}, {3, -3}, {0, 4}}) shape.mesh->triangles.push_back({{p[0], p[1], 0}, {0, 0, 1}, {0, 0}, {0, 255, 0, 255}});
    shape.mesh->radius = 5;
    std::fill_n(shape.emitter.color[1], 3, 1.0f);
    own::Effects narrow = e;
    narrow.tone.wide = false;
    for (const auto from : {own::ParticleColor::First, own::ParticleColor::Texture, own::ParticleColor::Between, own::ParticleColor::TextureAndSecond}) {
        shape.kind.look.color_from = from;
        const std::vector<uint8_t> px = w.show(with(narrow, {shape}), 10, 0.2f);
        REQUIRE(!px.empty());
        CHECK(at(px, 64, 48)[1] > 200 && at(px, 64, 48)[0] < 5);   // with a curve on the picture's own colours
    }
}

NXTEST(particles_way) {
    own::ParticleKind k;
    k.moves = true;
    k.pull[1] = -1;
    own::ParticleEmitter e;
    e.time = 5;
    e.step = 1;
    own::Particle p{{1, 2, 3}, 10, {4, 0, 0}, 3, {1, 1, 1}, 0.5f, {}, {}, own::kNoAxes};   // three units of time on its way with this step
    const auto is = [&](float drag, float x, float y) {
        k.drag = drag;
        float at[3];
        CHECK(own::place_of(k, e, p, nullptr, own::Way(drag), at) && std::abs(at[0] - x) < 1e-4f && std::abs(at[1] - y) < 1e-4f && at[2] == 3);
    };
    is(1, 1 + 0.5f * 12, 2 - 0.5f * 4.5f);
    is(0, 1 + 0.5f * 4, 2 - 0.5f * 3);
    is(0.5f, 1 + 0.5f * 4 * 1.75f, 2 - 0.5f * 2 * (3 - 0.875f / std::log(2.0f)));
    // Below 0 there is no number, and one that gets faster all the time is too far away in the end.
    float at[3];
    for (const float drag : {-1.0f, -0.5f}) CHECK(!own::place_of(k, e, p, nullptr, own::Way(drag), at));
    CHECK(own::place_of(k, e, p, nullptr, own::Way(1.5f), at));
    e.time = 400;
    CHECK(!own::place_of(k, e, p, nullptr, own::Way(1.5f), at) && own::place_of(k, e, p, nullptr, own::Way(0.9f), at));
    e.time = 3;                                             // born now: a step later it has gone for that step
    is(1, 1 + 0.5f * 4, 2 - 0.5f * 0.5f);
    e.step = 0;
    is(0, 1, 2);
    is(0.5f, 1, 2);
    k.moves = false;
    is(1, 1, 2);
    // No keys: as large as it was born. The middle of its shape is not where it is.
    e.size[0] = 1.9f;
    k.look.centre[0] = 0.75f;
    k.look.centre[1] = -1;
    k.look.keys[4] = 0;
    CHECK(own::reach_of(k.look, e, nullptr) == 1.9f * (0.7072f + 0.625f));
    // To the last digit in this order, so that the edge of the picture leaves out what it always did.
    k.look.keys[4] = 1;
    k.look.size[0][0] = 2.3f;
    CHECK(own::reach_of(k.look, e, nullptr) == 2.3f * (1.9f * (0.7072f + 0.625f)) && own::reach_of(k.look, e, nullptr) != 2.3f * 1.9f * (0.7072f + 0.625f));
    k.look = {};
    e.size[0] = 1;
    k.look.keys[4] = 2;
    k.look.size[0][0] = 1;
    k.look.size[1][1] = -3;                                 // the greatest of all keys
    e.size[2] = 2;
    own::ParticleMesh mesh;
    mesh.radius = 1.5f;
    CHECK(std::abs(own::reach_of(k.look, e, &mesh) - 9) < 1e-4f);
    CHECK(std::abs(own::reach_of(k.look, e, nullptr) - 6 * 0.7072f) < 1e-4f);
    for (const auto& [i, v] : {std::pair{0, -0.8f}, {1, -0.25f}, {2, 0.25f}, {3, 0.6f}}) k.look.cut[i] = v;   // farther than the plain square
    CHECK(own::reach_of(k.look, e, nullptr) > 6 && own::reach_of(k.look, e, nullptr) < 6.01f && std::abs(own::reach_of(k.look, e, &mesh) - 9) < 1e-4f);
    for (float& c : k.look.cut) c *= 0.1f;
    CHECK(std::abs(own::reach_of(k.look, e, nullptr) - 6 * 0.7072f) < 1e-4f);
}

// Reference geometry for the game's particle rules. Lay the same mesh out explicitly
// and compare the two pictures, including the side that faces the camera.
namespace {
namespace particle_test {
using V = std::array<float, 3>;
float dot(V a, V b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
float length(V a) { return std::sqrt(dot(a, a)); }
V times(V a, float scale) { return {a[0] * scale, a[1] * scale, a[2] * scale}; }
V add(V a, V b) { return {a[0] + b[0], a[1] + b[1], a[2] + b[2]}; }
V sub(V a, V b) { return add(a, times(b, -1)); }
V unit(V a) { return times(a, 1 / length(a)); }
V cross(V a, V b) { return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]}; }
V axis(const own::ParticleAxes& a, int i) { return {a[i], a[i + 4], a[i + 8]}; }
V world(const own::ParticleAxes& a, V v) {
    V result = {};
    for (int i = 0; i < 3; ++i) result = add(result, times(axis(a, i), v[i]));
    return result;
}
// Integrate the decaying initial speed and the response to a steady pull. Use double
// precision here so even two nearly equal positions give a useful last step.
V travel(V speed, V pull, double drag, double t) {
    const double change = std::expm1(t * std::log(drag));
    const double speed_time = drag == 1 ? t : change / (drag - 1);
    const double pull_time = drag == 1 ? t * t / 2 : (t - change / std::log(drag)) / (1 - drag);
    V result;
    for (int i = 0; i < 3; ++i) result[i] = static_cast<float>(speed[i] * speed_time + pull[i] * pull_time);
    return result;
}
// Right-handed rotation of one pair of coordinates about the remaining axis.
V rotate(V v, int axis, float radians) {
    const int i = (axis + 1) % 3, j = (axis + 2) % 3;
    const float c = std::cos(radians), s = std::sin(radians), x = v[i];
    v[i] = c * x - s * v[j];
    v[j] = s * x + c * v[j];
    return v;
}
float smooth(float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    return t * t * (3 - 2 * t);
}
}  // namespace particle_test
}  // namespace

// A downward pull in world space on a particle stretched along its path.
NXTEST(particles_pulled_in_the_world) {
    Rig r;
    REQUIRE(r.make());
    World w(r);
    REQUIRE(w.ok);
    const own::Effects e = even_sky();
    using Triple = std::array<float, 3>;
    constexpr own::ParticleAxes kTiltLong = {2, 0, 0, 10, 0, 0, -0.5f, 20, 0, 1, 0, 30}, kTurnLong = {0.8660254f, -0.5f, 0, 0, 1, 1.7320508f, 0, 0, 0, 0, 1, 0};
    constexpr float kSpot[3] = {0.4f, 2.2f, -5};       // where all of them are moved to, to be in the picture
    const auto thing = [] {
        Effect f = Effect(1, 2, 3, 0.4f).color(0, 0, 0);
        f.kind.look.facing = own::ParticleFacing::Velocity;
        f.kind.look.stretch = 1;
        f.emitter.time = 6;
        f.list[0].life = 100;
        f.list[0].born = 2;
        return f;
    };
    const auto stands = [&](const Triple& way) {
        Effect f = thing();
        std::copy_n(kSpot, 3, f.list[0].place);
        std::copy_n(way.data(), 3, f.list[0].velocity);
        return w.show(with(e, {f}), 10, 0.2f);
    };
    const struct { own::ParticleAxes axes; bool own_axes, world; Triple emitters_pull; float step; } cases[] = {
        {kTiltLong, false, true, {0, 0, 0.1f}, 0.5f}, {kTiltLong, true, true, {9, 9, 9}, 0.5f},
        {kTiltLong, false, false, {9, 9, 9}, 0.5f}, {kTurnLong, true, true, {9, 9, 9}, 0.5f},
        {kTurnLong, false, true, {-0.05f, -0.08660254f, 0}, 0.5f}, {kTiltLong, true, true, {9, 9, 9}, 0},
    };
    using namespace particle_test;
    constexpr Triple speed = {0.5f, 1, -0.25f}, down = {0, -0.1f, 0};
    const auto flight = [&](const auto& c) {
        Triple pull = c.world ? c.emitters_pull : down;
        if (c.world && c.own_axes)
            for (int i = 0; i < 3; ++i) pull[i] = dot(down, unit(axis(c.axes, i)));
        const auto path = [&](float t) { return travel(speed, pull, 0.9, t); };
        const Triple now = path(4 + c.step);
        // At rest the whole path gives the direction and the next unit of time gives the stretch.
        const Triple way = c.step ? times(sub(now, path(4)), 1 / c.step) : times(unit(now), length(sub(path(5), now)));
        const Triple place = add(Triple{1, 2, 3}, times(now, 0.8f));
        return std::pair{add(axis(c.axes, 3), world(c.axes, place)), world(c.axes, way)};
    };
    const std::vector<uint8_t> none = w.show(e, 10, 0.2f);
    REQUIRE(!none.empty());
    const auto differ = [](const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
        size_t n = 0;
        for (size_t i = 1; i < a.size() && i < b.size(); i += 4) n += std::abs(int{a[i]} - int{b[i]}) > 12;
        return n;
    };
    for (const auto& c : cases) {
        Effect f = thing();
        const auto [place, way] = flight(c);
        std::copy_n(speed.data(), 3, f.list[0].velocity);
        std::copy_n(down.data(), 3, f.kind.pull);
        std::copy_n(c.emitters_pull.data(), 3, f.emitter.pull);
        f.list[0].momentum = 0.8f;
        f.kind.moves = true;
        f.kind.world_pull = c.world;
        f.kind.drag = 0.9f;
        f.emitter.step = c.step;
        own::ParticleAxes axes = c.axes;
        for (int i = 0; i < 3; ++i) axes[4 * i + 3] += kSpot[i] - place[i];
        if (c.own_axes) f.list[0].axes = 0;
        else f.emitter.axes = axes;
        own::Effects all = with(e, {f});
        auto p = std::make_shared<own::Particles>(*all.particles);
        p->axes = {axes};
        all.particles = p;
        const std::vector<uint8_t> px = w.show(all, 10, 0.2f), one = stands(way);
        REQUIRE(!px.empty() && !one.empty());
        CHECK(differ(one, none) > 30);
        CHECK(differ(px, one) <= 2);                   // a point at its edge
    }
    CHECK(differ(stands(flight(cases[0]).second), stands(flight(cases[2]).second)) > 10);   // a pull that is not turned would be seen
}

// As in the game, face along the last step on the picture's plane or the emitter's.
NXTEST(particles_along_their_way) {
    Rig r;
    REQUIRE(r.make());
    World w(r);
    REQUIRE(w.ok);
    const own::Effects e = even_sky();
    using Facing = own::ParticleFacing;
    using Triple = std::array<float, 3>;
    using particle_test::cross;
    // A shape that no turn or mirror brings back onto itself, also from the side.
    const auto shape = std::make_shared<own::ParticleMesh>();
    shape->radius = 1.3f;
    for (const Triple& v : {Triple{0, 0, 0}, {1, 0, 0}, {1, 0.3f, 0}, {0, 0, 0}, {0, 1, 0}, {-0.2f, 1, 0}, {0, 0, 0}, {0, 0, 0.7f}, {0.2f, 0, 0.7f}, {0, 0, 0}, {0, 0, 0.7f}, {0, 0.2f, 0.7f}})
        shape->triangles.push_back({{v[0], v[1], v[2]}, {0, 0, 1}, {0, 0}, {255, 255, 255, 255}});
    const auto made = [&](const Triple& at, Facing facing) {
        Effect f = Effect(at[0], at[1], at[2], 2).color(0, 0, 0);
        f.mesh = shape;
        f.kind.look.facing = facing;
        return f;
    };
    const auto differ = [](const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
        size_t n = 0;
        for (size_t i = 1; i < a.size() && i < b.size(); i += 4) n += std::abs(int{a[i]} - int{b[i]}) > 12;
        return n;
    };
    const std::vector<uint8_t> none = w.show(e, 100, 0.05f);
    const auto stands = [&](const Effect& f, const Triple& at, const Triple& x, const Triple& y) {
        Effect laid = made({0, 0, 0}, Facing::PlaneXY);
        const Triple z = cross(x, y);
        for (int i = 0; i < 3; ++i) {
            laid.emitter.axes[4 * i] = x[i];
            laid.emitter.axes[4 * i + 1] = y[i];
            laid.emitter.axes[4 * i + 2] = z[i];
            laid.emitter.axes[4 * i + 3] = at[i];
        }
        const std::vector<uint8_t> is = w.show(with(e, {f}), 100, 0.05f), as = w.show(with(e, {laid}), 100, 0.05f), empty = w.show(e, 100, 0.05f);
        REQUIRE(!is.empty() && !as.empty() && !empty.empty());
        CHECK(differ(as, empty) > 20);
        CHECK(differ(is, as) <= 3);                    // points at an edge
    };
    // The eye at 0, looking down a little.
    const float down[16] = {1, 0, 0, 0, 0, 0.8f, -0.6f, 0, 0, 0, 0, 0.1f, 0, -0.6f, -0.8f, 0};
    w.camera = down;
    constexpr own::ParticleAxes kPlain = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0}, kTurned = {0, -1, 0, 0, 1, 0, 0, 0, 0, 0, 1, 0};
    using namespace particle_test;
    const auto check_axes = [&](const Effect& f, Triple at, Triple way) {
        const bool plane = f.kind.look.facing == Facing::VelocityPlane;
        Triple other = plane ? axis(f.emitter.axes, 1) : Triple{0, 0.6f, 0.8f};
        if (!f.kind.moves) {
            // Even at rest the game picks a side. Bias a parallel velocity toward world z.
            way[2] += 1e-6f;
            if (plane && length(cross(way, other)) < 1e-4f * length(way)) way[2] += 2e-4f * length(way);
        }
        if (plane && length(cross(way, other)) < 1e-5f * length(way)) other = axis(f.emitter.axes, 2);
        stands(f, at, unit(cross(way, other)), unit(way));
    };
    const struct { Facing facing; own::ParticleAxes axes; Triple way; } cases[] = {
        {Facing::Velocity, kPlain, {0.3f, 0, 0}}, {Facing::Velocity, kPlain, {0.3f, 0.4f, 0}}, {Facing::Velocity, kTurned, {0.3f, 0.4f, 0}},
        {Facing::Velocity, kPlain, {}}, {Facing::Velocity, kPlain, {1e-6f, 0, 0}}, {Facing::Velocity, kPlain, {1e-4f, 0, 0}},
        {Facing::VelocityPlane, kPlain, {0.3f, 0, 0}}, {Facing::VelocityPlane, kPlain, {0.3f, 0.4f, 0}}, {Facing::VelocityPlane, kTurned, {0.3f, 0.4f, 0}},
        {Facing::VelocityPlane, kPlain, {}}, {Facing::VelocityPlane, kPlain, {1e-6f, 0, 0}}, {Facing::VelocityPlane, kPlain, {0, 0.003f, 0}},
        {Facing::VelocityPlane, kPlain, {0, 30, 0}}, {Facing::VelocityPlane, kPlain, {0, -0.3f, 0}},
    };
    const Triple middle = {0.2f, -3, -4};
    for (const auto& c : cases) {
        Effect f = made({0, 0, 0}, c.facing);
        f.emitter.axes = c.axes;
        for (int i = 0; i < 3; ++i) f.emitter.axes[4 * i + 3] = middle[i];
        std::copy_n(c.way.data(), 3, f.list[0].velocity);
        check_axes(f, middle, world(c.axes, c.way));
    }
    // Aside from the middle of the picture it stands as it does there.
    for (const Triple& at : {Triple{3, -1, -4}, {0, -1, -4}}) {
        Effect f = made(at, Facing::Velocity);
        f.list[0].velocity[1] = 1;
        check_axes(f, at, {0, 1, 0});
    }
    // Those that a formula moves. They start at the emitter, 1: how long ago. Their way is the last step's, and the whole one where that is less than a millimetre.
    const struct { Facing facing; float age, step; Triple speed, pull; float drag, scale; } flights[] = {
        {Facing::Velocity, 3, 1, {0.5f, 0, 0}, {0, 0, 0}, 1, 1},
        {Facing::Velocity, 3, 1, {0.5f, 0, 0}, {0, -0.25f, 0}, 1, 1},
        {Facing::Velocity, 3, 1, {0.5f, 0, 0}, {0, -0.25f, 0}, 0.5f, 1},
        {Facing::Velocity, 20, 1, {0.5f, 0.25f, 0}, {0, 0, 0}, 0.5f, 1},
        {Facing::Velocity, 1, 1, {0.0004f, 0, 0}, {0, 0.0002f, 0}, 1, 1},
        {Facing::Velocity, 1, 1, {0.0004f, 0, 0}, {0, 0.0002f, 0}, 1, 4},
        {Facing::Velocity, 3, 0, {0.5f, 0, 0}, {0, -0.25f, 0}, 1, 1},
        {Facing::VelocityPlane, 3, 1, {0, 0.3f, 0}, {0, 0, 0}, 1, 1},   // here nothing is added to the way
    };
    for (const auto& c : flights) {
        Effect f = made({0, 0, 0}, c.facing);
        f.kind.moves = true;
        f.kind.drag = c.drag;
        std::copy_n(c.pull.data(), 3, f.kind.pull);
        std::copy_n(c.speed.data(), 3, f.list[0].velocity);
        f.list[0].life = 100;
        f.emitter.time = c.age;
        f.emitter.step = c.step;
        const Triple at = travel(c.speed, c.pull, c.drag, c.age + c.step);
        const Triple last = sub(at, travel(c.speed, c.pull, c.drag, c.age));
        for (int i = 0; i < 3; ++i) {
            f.emitter.axes[4 * i + i] = c.scale;
            f.emitter.axes[4 * i + 3] = middle[i] - c.scale * at[i];
        }
        check_axes(f, middle, c.scale * length(last) < 0.001f ? at : last);
    }
    // An upright one stays level where the camera is rolled.
    const Triple back = {0, 0.6f, 0.8f};
    Triple up = {0.6f, 0.8f, 0};
    const float along = up[1] * back[1], size = std::sqrt(1 - along * along);
    for (int i = 0; i < 3; ++i) up[i] = (up[i] - along * back[i]) / size;
    const Triple right = cross(up, back);
    const float rolled[16] = {right[0], right[1], right[2], 0, up[0], up[1], up[2], 0, 0, 0, 0, 0.1f, 0, -0.6f, -0.8f, 0};
    w.camera = rolled;
    stands(made(middle, Facing::Upright), middle, {1, 0, 0}, {0, 1, 0});
    Effect level = made(middle, Facing::Velocity);
    level.list[0].velocity[0] = 0.14142f;
    level.list[0].velocity[1] = 0.98995f;
    check_axes(level, middle, {level.list[0].velocity[0], level.list[0].velocity[1], 0});
    w.camera = nullptr;
}

// The game's upright particles include the direction to the camera in their turn.
// A tilted one therefore leans to the same side of the world from different viewpoints.
NXTEST(particles_that_lean) {
    Rig r;
    REQUIRE(r.make());
    World w(r);
    REQUIRE(w.ok);
    const own::Effects e = even_sky();
    using Facing = own::ParticleFacing;
    using Triple = std::array<float, 3>;
    const auto shape = std::make_shared<own::ParticleMesh>();
    shape->radius = 1.3f;
    for (const Triple& v : {Triple{0, 0, 0}, {1, 0, 0}, {1, 0.3f, 0}, {0, 0, 0}, {0, 1, 0}, {-0.2f, 1, 0}, {0, 0, 0}, {0, 0, 0.7f}, {0.2f, 0, 0.7f}, {0, 0, 0}, {0, 0, 0.7f}, {0, 0.2f, 0.7f}})
        shape->triangles.push_back({{v[0], v[1], v[2]}, {0, 0, 1}, {0, 0}, {255, 255, 255, 255}});
    const auto made = [&](const Triple& at, Facing facing) {
        Effect f = Effect(at[0], at[1], at[2], 2).color(0, 0, 0);
        f.mesh = shape;
        f.kind.look.facing = facing;
        return f;
    };
    const float camera[16] = {0.8f, 0, -0.6f, 0, -0.36f, 0.8f, -0.48f, 0, 0, 0, 0, 0.1f, -0.48f, -0.6f, -0.64f, 0};
    w.camera = camera;
    const Triple ahead = {-2.4f, -3, -3.2f}, aside = {-0.8f, -3.2f, -4};
    const struct { Facing facing; Triple at, turn; } cases[] = {
        {Facing::Upright, ahead, {0.6f, 0, 0}}, {Facing::Upright, ahead, {0, 0, 0.5f}}, {Facing::Upright, aside, {0.6f, 0.35f, -0.25f}},
        {Facing::UprightCamera, ahead, {0.6f, 0, 0}}, {Facing::UprightCamera, aside, {0, 0, 0.5f}}, {Facing::UprightCamera, aside, {0.6f, 0.35f, -0.25f}},
    };
    const std::vector<uint8_t> none = w.show(e, 100, 0.05f);
    const auto differ = [](const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
        size_t n = 0;
        for (size_t i = 1; i < a.size() && i < b.size(); i += 4) n += std::abs(int{a[i]} - int{b[i]}) > 12;
        return n;
    };
    for (const auto& c : cases) {
        Effect f = made(c.at, c.facing), laid = made({0, 0, 0}, Facing::PlaneXY);
        f.kind.look.turn = own::ParticleTurn::Yzx;
        std::copy_n(c.turn.data(), 3, f.list[0].turn);
        const Triple view = c.facing == Facing::Upright ? ahead : c.at;
        const auto turn = [&](Triple v) {
            using particle_test::rotate;
            v = rotate(v, 1, c.turn[1] + std::atan2(-view[0], -view[2]));
            return rotate(rotate(v, 2, c.turn[2]), 0, c.turn[0]);
        };
        const Triple x = turn({1, 0, 0}), y = turn({0, 1, 0}), z = turn({0, 0, 1});
        for (int i = 0; i < 3; ++i) {
            laid.emitter.axes[4 * i] = x[i];
            laid.emitter.axes[4 * i + 1] = y[i];
            laid.emitter.axes[4 * i + 2] = z[i];
            laid.emitter.axes[4 * i + 3] = c.at[i];
        }
        const std::vector<uint8_t> is = w.show(with(e, {f}), 100, 0.05f), as = w.show(with(e, {laid}), 100, 0.05f);
        REQUIRE(!is.empty() && !as.empty());
        CHECK(differ(as, none) > 20);
        CHECK(differ(is, as) <= 3);                    // points at an edge
    }
    w.camera = nullptr;
}

// What a particle took of the one that set it free is on its first colour and alpha: it looks like one of an emitter with that product. The second ones stay.
NXTEST(particles_tinted_from_birth) {
    Rig r;
    REQUIRE(r.make());
    World w(r);
    REQUIRE(w.ok);
    const own::Effects e = even_sky();
    const auto made = [&](std::array<float, 3> place, std::array<float, 4> color, own::ParticleFacing facing) {
        Effect f = Effect(place[0], place[1], place[2], 1).color(color[0], color[1], color[2], color[3]);
        f.kind.look.alpha_from = own::ParticleAlpha::Both;
        f.kind.look.color_from = own::ParticleColor::TextureAndSecond;
        f.kind.look.facing = facing;
        const float second[4] = {0.05f, 0.1f, 0.15f, 0.8f};
        std::copy_n(second, 4, f.emitter.color[1]);
        f.list[0].size[0] = 0.5f;
        if (facing == own::ParticleFacing::PlaneXY) f.emitter.axes = {0, 1, 0, 0, -1, 0, 0, 0, 0, 0, 1, 0};   // a quarter around, as its narrow side shows
        return f;
    };
    for (const auto facing : {own::ParticleFacing::Camera, own::ParticleFacing::PlaneXY}) {
        const bool lies = facing == own::ParticleFacing::PlaneXY;
        const auto at = [&](float x, float y) { return lies ? std::array<float, 3>{-y, x, -5} : std::array<float, 3>{x, y, -5}; };
        Effect two = made(at(-1, 2), {0.5f, 0.4f, 0.2f, 0.5f}, facing);
        two.list.push_back(two.list[0]);
        std::copy_n(at(1, 2).data(), 3, two.list[1].place);
        two.list.push_back(two.list[0]);
        std::copy_n(at(2, 2).data(), 3, two.list[2].place);
        two.tints = {{2, 0.5f, 3, 0.5f}, {0, 1.5f, 0.25f, 2}, {1, 1, 1, 1}};
        Effect other = made(at(0, 2), {0.5f, 0.5f, 0.5f, 1}, facing);
        other.tints = {{0.5f, 1, 2, 0.25f}};
        const Effect one[4] = {made(at(0, 2), {0.25f, 0.5f, 1, 0.25f}, facing), made(at(-1, 2), {1, 0.2f, 0.6f, 0.25f}, facing), made(at(1, 2), {0, 0.6f, 0.05f, 1}, facing),
                               made(at(2, 2), {0.5f, 0.4f, 0.2f, 0.5f}, facing)};
        const std::vector<uint8_t> is = w.show(with(e, {other, two}), 10, 0.05f), as = w.show(with(e, {one[0], one[1], one[2], one[3]}), 10, 0.05f), none = w.show(e, 10, 0.05f);
        REQUIRE(!is.empty() && !as.empty() && !none.empty());
        size_t differ = 0, seen = 0;
        for (size_t i = 0; i < is.size(); ++i) {
            differ += !near(is[i], as[i], 1);
            seen += !near(as[i], none[i], 8);
        }
        CHECK_EQ(differ, size_t{0});
        CHECK(seen > 400);
    }
}

// As in the game, the first random number selects a colour for the particle's entire life.
// Draw a second particle with that colour set directly. Use a sixteenth of the light to avoid clipping.
NXTEST(particles_colors_by_chance) {
    Rig r;
    REQUIRE(r.make());
    World w(r);
    REQUIRE(w.ok);
    const own::Effects e = even_sky();
    const auto show = [&](Effect f, float age) {
        f.emitter.time = age;
        f.kind.look.blend = Blend::Whole;
        return w.show(with(e, {f}), 10, 0.2f);
    };
    const auto keys = [](uint32_t count, float x) {
        Effect f = Effect(0, 2, -5, 4).color(2 / 16.0f, 0.5f / 16, 1 / 16.0f, 0.5f);
        Look& l = f.kind.look;
        l.color[0] = {{{0.1f, 0.2f, 0.3f, 0}, {0.5f, 0.25f, 0.75f, 0}, {0.8f, 0.6f, 0.4f, 0}, {0.2f, 0.9f, 0.7f, 0}, {0.3f, 0.3f, 0.9f, 0}, {0.6f, 0.1f, 0.2f, 0}, {0.7f, 0.7f, 0.1f, 0}, {0.9f, 0.4f, 0.5f, 0}}};
        l.alpha[0][0][0] = 0.5f;
        l.keys[0] = count;
        l.keys[2] = 1;
        l.color_scale = 4;
        l.by_chance = 1;
        f.list[0].random[0] = x;
        return f;
    };
    const auto plain = [](const Effect& f) {
        const Look& l = f.kind.look;
        const int layer = l.more & Look::kSecondColor ? 1 : 0;
        const auto count = l.keys[layer];
        const auto index = std::min(count - 1, static_cast<uint32_t>(count * f.list[0].random[0]));
        const auto channel = [&](int i) { return f.emitter.color[layer][i] * l.color_scale * l.color[layer][index][i]; };
        return Effect(0, 2, -5, 4).color(channel(0), channel(1), channel(2), f.emitter.color[0][3] * l.alpha[0][0][0]);
    };
    const auto same = [&](const Effect& f, float age) {
        const std::vector<uint8_t> px = show(f, age), one = show(plain(f), age);
        REQUIRE(!px.empty() && !one.empty());
        for (int i = 0; i < 3; ++i) CHECK(near(at(px, 50, 48)[i], at(one, 50, 48)[i], 1));
    };
    for (const float age : {1.0f, 9.0f})
        for (float x : {0.0f, 0.1f, 0.2499f, 0.25f, 0.6f, 0.9999f, 1.0f}) same(keys(4, x), age);
    for (uint32_t count : {2u, 3u, 8u})
        for (float x : {0.4f, 0.7f, 0.95f}) same(keys(count, x), 4);
    Effect again = keys(4, 0.6f);
    again.kind.look.repeat[0] = 3;
    same(again, 5);
    // The second color, by its own count, but by the same number.
    for (float x : {0.1f, 0.6f}) {
        Effect f = keys(4, x);
        Look& l = f.kind.look;
        const float second[] = {1 / 16.0f, 3 / 16.0f, 0.25f / 16, 0.75f};
        std::copy_n(second, 4, f.emitter.color[1]);
        f.list[0].random[1] = 0.61f;
        l.color[1][0] = {0.15f, 0.35f, 0.55f, 0};
        l.color[1][1] = {0.65f, 0.45f, 0.25f, 0};
        l.keys[1] = 2;
        l.by_chance = 3;
        l.more = Look::kSecondColor;
        same(f, 2.5f);
    }
    // The four are not alike in the picture: a wrong key would be seen.
    std::array<std::vector<uint8_t>, 4> seen;
    for (int i = 0; i < 4; ++i) {
        seen[i] = show(plain(keys(4, (i + 0.5f) / 4)), 4);
        REQUIRE(!seen[i].empty());
        for (int j = 0; j < i; ++j) CHECK(std::abs(at(seen[i], 50, 48)[0] - at(seen[j], 50, 48)[0]) > 5);
    }
}

// All that turns a particle at once, against corners that are worked out here: the angle it was born with, a part of it by chance, a speed that is partly
// by chance too and gets less, and for each axis half of them the other way. The angles are worked out by hand.
NXTEST(particles_turns_together) {
    Rig r;
    REQUIRE(r.make());
    World w(r);
    REQUIRE(w.ok);
    const own::Effects e = even_sky();
    const std::array<float, 3> some = {0.75f, 0.25f, 0.875f}, others = {0.25f, 0.75f, 0.125f};
    constexpr uint32_t kAll = Look::kFlipTurnX | Look::kFlipTurnY | Look::kFlipTurnZ;
    struct Case {
        std::array<float, 3> random;
        uint32_t flips;
        float age, drag;
        bool repeats;                                  // its size, else it has no keys
        std::array<float, 3> angle;
        float size;
    };
    // By chance: 0.2, -0.1, 0.3 for some and the other way for others. The speeds: 0.2, 0.24, 0.28 and 0.2, 0.08, -0.12.
    const Case cases[] = {
        {some, 0, 2, 0.5f, false, {0.8f, 0.46f, 0.82f}, 1},            // 1.5 times its speed
        {some, kAll, 2, 0.5f, false, {0.8f, -0.66f, -0.22f}, 1},        // y and z the other way
        {some, Look::kFlipTurnY, 2, 0.5f, true, {0.8f, -0.66f, 0.82f}, 0.6875f},
        {some, Look::kFlipTurnZ, 2, 0.5f, false, {0.8f, 0.46f, -0.22f}, 1},
        {others, kAll, 2, 0.5f, true, {-0.8f, 0.42f, -0.38f}, 0.8125f},   // x the other way
        {others, 0, 2, 1, false, {0.5f, 0.46f, -0.44f}, 1},
        {some, kAll, 2, 0, true, {0.7f, -0.54f, -0.08f}, 0.6875f},
        {some, kAll, 0, 0.5f, false, {0.5f, -0.3f, 0.2f}, 1},             // born now
        {others, kAll, 0, 0.5f, true, {-0.5f, 0.3f, -0.2f}, 0.9375f},
    };
    const std::vector<uint8_t> none = w.show(e, 10, 0.05f);
    REQUIRE(!none.empty());
    for (const Case& c : cases) {
        Effect f = Effect(0, 2, -5, 1).color(0, 0, 0);
        own::Particle& p = f.list[0];
        Look& l = f.kind.look;
        std::copy_n(c.random.data(), 3, p.random);
        p.born = 5 - c.age;
        p.size[0] = 4;
        p.size[1] = 3;
        p.turn[0] = 0.3f;
        p.turn[1] = 0.2f;
        p.turn[2] = 0.1f;
        l.turn = own::ParticleTurn::Yzx;
        l.flags = c.flips;
        l.turn_drag = c.drag;
        for (int i = 0; i < 3; ++i) {
            l.turn_random[i] = std::array{0.8f, 0.4f, 0.8f}[i];
            l.turn_speed[i] = std::array{0.2f, 0.16f, 0.08f}[i];
            l.turn_speed_random[i] = std::array{1.2f, 0.64f, 0.32f}[i];
        }
        l.centre[0] = 0.5f;
        l.centre[1] = -0.4f;
        if (c.repeats) {                               // from 1 to a half in 8, and each begins half its number later
            l.keys[4] = 2;
            for (int i = 0; i < 3; ++i) {
                l.size[0][i] = 1;
                l.size[1][i] = 0.5f;
            }
            l.size[1][3] = 1;
            l.repeat[4] = 8;
            l.repeat_random[4] = 0.5f;
        }
        const float cx = std::cos(c.angle[0]), sx = std::sin(c.angle[0]), cy = std::cos(c.angle[1]), sy = std::sin(c.angle[1]), cz = std::cos(c.angle[2]), sz = std::sin(c.angle[2]);
        float px[4], py[4], farthest = 0;
        for (int i = 0; i < 4; ++i) {                  // around it
            const float x = ((i == 1 || i == 2 ? 0.5f : -0.5f) + 0.25f) * 4 * c.size, y = ((i < 2 ? -0.5f : 0.5f) - 0.2f) * 3 * c.size;
            const float x1 = cy * x, z1 = -sy * x;                             // about y
            const float x2 = cz * x1 - sz * y, y2 = sz * x1 + cz * y;          // about z
            const float y3 = cx * y2 - sx * z1, z3 = sx * y2 + cx * z1;        // about x
            px[i] = 64 + 64 * x2 / (5 - z3);
            py[i] = 48 - 48 * y3 / (5 - z3);
            farthest = std::max(farthest, std::sqrt(x * x + y * y));
        }
        CHECK(own::reach_of(l, f.emitter, nullptr) * 4 >= farthest);
        const std::vector<uint8_t> got = w.show(with(e, {f}), 10, 0.05f);
        REQUIRE(!got.empty());
        int inside = 0, outside = 0, wrong = 0;
        for (uint32_t y = 0; y < kH; ++y)
            for (uint32_t x = 0; x < kW; ++x) {
                float least = 1e9f;                    // how far within the nearest edge
                for (int i = 0; i < 4; ++i) {
                    const float ax = px[(i + 1) % 4] - px[i], ay = py[(i + 1) % 4] - py[i];
                    least = std::min(least, (ay * (x + 0.5f - px[i]) - ax * (y + 0.5f - py[i])) / std::hypot(ax, ay));
                }
                if (std::abs(least) < 1.5f) continue;
                const bool dark = at(got, x, y)[1] < 10;
                (least > 0 ? inside : outside) += 1;
                wrong += dark != (least > 0 || at(none, x, y)[1] < 10);
            }
        CHECK(inside > 100 && outside > 4000);
        CHECK_EQ(wrong, 0);
    }
}

NXTEST(particles_shapes) {
    Rig r;
    REQUIRE(r.make());
    World w(r);
    REQUIRE(w.ok);
    const own::Effects e = even_sky();
    const auto dark = [&](const std::vector<uint8_t>& px, uint32_t x, uint32_t y) { return at(px, x, y)[1] < 10; };
    using Facing = own::ParticleFacing;
    // 4 wide and 1 high, at eye level or 2 below. A quarter turn of its emitter stands the planes on their side.
    const auto show = [&](Facing facing, float y, const std::function<void(Effect&)>& more = {}, bool top_first = true) {
        Effect f = Effect(0, y, -5, 1).color(0, 0, 0);
        f.kind.look.facing = facing;
        f.list[0].size[0] = 4;
        if (more) more(f);
        return w.show(with(e, {f}), 10, 0.05f, top_first);
    };
    for (const Facing facing : {Facing::Screen, Facing::Camera, Facing::UprightCamera, Facing::PlaneXY, Facing::Upright}) {
        const std::vector<uint8_t> px = show(facing, 2);
        REQUIRE(!px.empty());
        CHECK(dark(px, 45, 48) && dark(px, 82, 48) && !dark(px, 64, 38) && !dark(px, 30, 48));
    }
    const std::vector<uint8_t> edge = show(Facing::PlaneXZ, 2), floor = show(Facing::PlaneXZ, 0, [](Effect& f) { f.list[0].size[1] = 4; });
    REQUIRE(!edge.empty() && !floor.empty());
    CHECK(!dark(edge, 45, 46) && dark(floor, 64, 48 + 19) && !dark(floor, 64, 48 + 40));
    // One that lies on the ground spins there: a quarter turn about y, and it is long away from the camera instead of across.
    const std::vector<uint8_t> across = show(Facing::PlaneXZ, 0), spun = show(Facing::PlaneXZ, 0, [](Effect& f) {
        f.kind.look.turn = own::ParticleTurn::Yzx;
        f.list[0].turn[1] = 3.14159265f / 2;
    });
    REQUIRE(!across.empty() && !spun.empty());
    CHECK(dark(across, 45, 48 + 19) && dark(across, 82, 48 + 19) && !dark(across, 64, 48 + 14));
    CHECK(!dark(spun, 45, 48 + 19) && dark(spun, 64, 48 + 19) && dark(spun, 64, 48 + 15) && dark(spun, 60, 48 + 29));
    for (const bool flat : {false, true}) {            // the high side goes along the way. One of the two lies on the emitter's ground
        const std::vector<uint8_t> px = show(flat ? Facing::VelocityPlane : Facing::Velocity, flat ? 0.0f : 2.0f, [](Effect& f) {
            f.list[0].velocity[0] = 1;
            f.list[0].size[0] = 1;
            f.list[0].size[1] = 4;
        });
        REQUIRE(!px.empty());
        const uint32_t y = flat ? 48 + 19 : 48;
        CHECK(dark(px, 45, y) && dark(px, 82, y) && !dark(px, 64, y - 10));
    }
    // Turned by a quarter, by the emitter, by its own axes and by itself.
    const auto upright = [&](const std::vector<uint8_t>& px) { return !px.empty() && dark(px, 64, 34) && dark(px, 64, 62) && !dark(px, 50, 48); };
    CHECK(upright(show(Facing::PlaneXY, 0, [](Effect& f) {
        f.emitter.axes = {0, -1, 0, 0, 1, 0, 0, 2, 0, 0, 1, 0};
    })));
    CHECK(upright(show(Facing::Screen, 2, [](Effect& f) {
        f.kind.look.turn = own::ParticleTurn::Z;
        f.list[0].turn[2] = 3.14159265f / 2;
    })));
    CHECK(upright(show(Facing::Screen, 2, [](Effect& f) {                   // five units of time, a tenth of a turn less a half each
        f.kind.look.turn = own::ParticleTurn::Yzx;
        f.kind.look.turn_speed[2] = 3.14159265f / 10;
    })));
    {
        Effect f = Effect(2, 0, 0, 1).color(0, 0, 0);
        f.kind.look.facing = Facing::PlaneXY;
        f.list[0].size[0] = 4;
        f.list[0].axes = 0;
        own::Effects x = with(e, {f});
        auto p = std::make_shared<own::Particles>(*x.particles);
        p->axes.push_back({0, -1, 0, 0, 1, 0, 0, 0, 0, 0, 1, -5});
        x.particles = p;
        CHECK(upright(w.show(x, 10, 0.05f)));
    }
    // It moves: at first upwards, then the ground pulls it back. Without `moves` it stays where it was put.
    const auto thrown = [&](bool moves, float time) {
        Effect f = Effect(0, 2, -5, 1).color(0, 0, 0);
        f.kind.moves = moves;
        f.kind.pull[1] = -1;
        f.list[0].velocity[1] = 2;
        f.emitter.time = time;
        return w.show(with(e, {f}), 10, 0.05f);
    };
    const std::vector<uint8_t> up = thrown(true, 2), back = thrown(true, 4), still = thrown(false, 2);   // 2 * 2 - 2 * 2 / 2 = 2 units higher
    REQUIRE(!up.empty() && !back.empty() && !still.empty());
    CHECK(dark(up, 64, 48 - 19) && !dark(up, 64, 48) && dark(back, 61, 48) && dark(still, 61, 48));
    // How far up it is after some time when it keeps a part of its speed, in units: 9.6 pixels each.
    const auto rises = [&](float drag, float pull, float time, float step, float speed) {
        Effect f = Effect(0, 1, -5, 0.5f).color(0, 0, 0);
        f.kind.moves = true;
        f.kind.drag = drag;
        f.kind.pull[1] = pull;
        f.list[0].velocity[1] = speed;
        f.list[0].born = f.emitter.time = 1;
        f.emitter.time += time;
        f.emitter.step = step;
        const std::vector<uint8_t> px = w.show(with(e, {f}), 10, 0.05f);
        uint32_t first = 96, last = 0;
        for (uint32_t y = 0; y < 96 && !px.empty(); ++y)
            if (dark(px, 64, y)) first = std::min(first, y), last = y;
        return first > last ? -99.0f : (48 + 9.6f - (first + last + 1) * 0.5f) / 9.6f;
    };
    for (const float time : {0.5f, 2.0f, 9.0f}) {      // at 0 it goes once by its speed and stays there, and what pulls it goes on
        CHECK(std::abs(rises(0, 0, time, 0.5f, 2) - 2) < 0.12f);
        CHECK(std::abs(rises(0, -0.25f, time - 0.5f, 0.5f, 3) - (3 - 0.25f * time)) < 0.12f);
    }
    CHECK(std::abs(rises(0, 0, 0, 0, 2)) < 0.12f);       // born now
    CHECK(std::abs(rises(0.5f, 0, 2, 0, 2) - 3) < 0.12f && std::abs(rises(0.5f, 0, 9, 0, 1.5f) - 3) < 0.12f);
    CHECK(std::abs(rises(2, 0, 2, 0, 1) - 3) < 0.12f);       // it gets faster: (1 - 2 * 2) / (1 - 2)
    CHECK(std::abs(rises(1, 0, 2, 0.5f, 1) - 2.5f) < 0.12f);
    // One that has come to rest still lies along its way. It is drawn out by all of that, 1 here, as if it were the way of its last step, which is half a unit.
    for (const Facing facing : {Facing::Velocity, Facing::VelocityPlane})
        for (const float stretch : {0.0f, 0.5f}) {
            const bool flat = facing == Facing::VelocityPlane;
            const std::vector<uint8_t> px = show(facing, flat ? 0.0f : 2.0f, [&](Effect& f) {
                f.kind.moves = true;
                f.kind.drag = 0;
                f.kind.look.stretch = stretch;
                f.emitter.step = 0.5f;
                f.list[0].place[0] = -1;
                f.list[0].velocity[0] = 1;
                f.list[0].size[0] = 1;
                f.list[0].size[1] = 4;
            });
            REQUIRE(!px.empty());
            const uint32_t y = flat ? 48 + 19 : 48;
            const uint32_t half = stretch > 0 ? 38 : 26;   // 2, and 2 times 0.5 times the cosine to its corner
            CHECK(dark(px, 64 - half + 5, y) && dark(px, 64 + half - 6, y) && !dark(px, 64, y - 10) && !dark(px, 64 - half - 6, y) && !dark(px, 64 + half + 6, y));
        }
    CHECK(upright(show(Facing::Screen, 2, [](Effect& f) {                   // and its turning: once by its speed
        f.kind.look.turn = own::ParticleTurn::Yzx;
        f.kind.look.turn_speed[2] = 3.14159265f / 2;
        f.kind.look.turn_drag = 0;
        f.emitter.time = 4;
    })));
    // A mesh, seen from one side only, in both directions of the rows.
    for (const bool top_first : {true, false})
        for (const uint32_t side : {0u, 1u, 2u}) {
            Effect f = Effect(0, 2, -5, 4);
            f.mesh = std::make_shared<own::ParticleMesh>();
            f.mesh->radius = 0.7072f;
            for (const auto& [x, y] : {std::pair{-0.5f, -0.5f}, {0.5f, -0.5f}, {0.5f, 0.5f}}) f.mesh->triangles.push_back({{x, y, 0}, {0, 0, 1}, {0, 0}, {255, 0, 0, 255}});
            f.kind.look.facing = Facing::PlaneXY;
            f.kind.look.side = side;
            const std::vector<uint8_t> px = w.show(with(e, {f}), 10, 0.05f, top_first);
            REQUIRE(!px.empty());
            const uint32_t low = top_first ? 60 : 35, high = top_first ? 35 : 60;
            CHECK_EQ(at(px, 80, low)[0] > 150 && at(px, 80, low)[1] < 10, side != 2);
            CHECK(at(px, 48, high)[1] > 50);
        }
    // What of its own colour a mesh gives: it looks like one whose colour is that from the start.
    const auto colored = [&](std::array<uint8_t, 4> c, own::ParticleInput color, own::ParticleInput alpha) {
        Effect f = Effect(0, 2, -5, 4);
        f.mesh = std::make_shared<own::ParticleMesh>();
        f.mesh->radius = 0.7072f;
        for (const auto& [x, y] : {std::pair{-0.5f, -0.5f}, {0.5f, -0.5f}, {0.5f, 0.5f}}) f.mesh->triangles.push_back({{x, y, 0}, {0, 0, 1}, {0, 0}, {c[0], c[1], c[2], c[3]}});
        f.kind.look.facing = Facing::PlaneXY;
        f.kind.look.shape_color = color;
        f.kind.look.shape_alpha = alpha;
        return w.show(with(e, {f}), 10, 0.05f);
    };
    using I = own::ParticleInput;
    const std::array<uint8_t, 4> own_color{51, 102, 204, 153};
    struct Taken { I color, alpha; std::array<uint8_t, 4> is; };
    for (const Taken& t : {Taken{I::Own, I::Own, {51, 102, 204, 153}}, {I::One, I::Own, {255, 255, 255, 153}}, {I::Inverse, I::Own, {204, 153, 51, 153}}, {I::Other, I::Own, {153, 153, 153, 153}},
                           {I::OtherInverse, I::Own, {102, 102, 102, 153}}, {I::Own, I::One, {51, 102, 204, 255}}, {I::Own, I::Inverse, {51, 102, 204, 102}}, {I::Own, I::Other, {51, 102, 204, 51}},
                           {I::Own, I::OtherInverse, {51, 102, 204, 204}}, {I::One, I::Other, {255, 255, 255, 51}}}) {
        const std::vector<uint8_t> px = colored(own_color, t.color, t.alpha), is = colored(t.is, I::Own, I::Own);
        REQUIRE(!px.empty() && !is.empty());
        for (int k = 0; k < 3; ++k) CHECK(near(at(px, 80, 60)[k], at(is, 80, 60)[k], 1));
        if (t.color != I::Own || t.alpha != I::Own) CHECK(std::memcmp(at(px, 80, 60), at(colored(own_color, I::Own, I::Own), 80, 60), 3) != 0);
    }
    // Colour and size over its life, here at a half of it, and one that starts again after 4.
    Effect f = Effect(0, 2, -5, 8);
    Look& l = f.kind.look;
    l.keys[0] = l.keys[4] = 3;
    l.color[0] = {{{0, 0, 0, 0}, {1, 1, 1, 0.25f}, {0, 0, 0, 0.75f}}};
    l.size = {{{1, 1, 1, 0}, {0, 0, 0, 0.25f}, {1, 1, 1, 0.75f}}};
    const std::vector<uint8_t> middle = w.show(with(e, {f}), 10, 0.05f);
    l.repeat[0] = l.repeat[4] = 4;             // 5 is a quarter of the second time
    l.size[1] = {1, 1, 1, 0.25f};
    const std::vector<uint8_t> again = w.show(with(e, {f}), 10, 0.05f);
    REQUIRE(!middle.empty() && !again.empty());
    CHECK(near(at(middle, 50, 48)[1], shown_as(0.5f, e), 2) && !near(at(middle, 30, 48)[1], shown_as(0.5f, e), 2));
    CHECK(near(at(again, 30, 48)[1], shown_as(1, e), 2));
    // The size swings, the width and the height each in its own way.
    const auto swung = [&](float y, float size, float wide, float high) {
        Effect s = Effect(0, y, -5, size).color(0, 0, 0);
        s.kind.look.flags |= Look::kWaveSize;
        s.kind.look.wave = own::ParticleWave::Sine;    // hardly begun: all of it is taken off
        s.kind.look.wave_period = s.kind.look.wave_high[1] = 1e9f;
        s.kind.look.wave_amount = wide;
        s.kind.look.wave_high[0] = high;
        return w.show(with(e, {s}), 10, 0.05f);
    };
    const std::vector<uint8_t> flat = swung(2, 4, 0, 0.5f), slim = swung(2, 4, 0.5f, 0), tall = swung(8, 1, 0, -3);
    REQUIRE(!flat.empty() && !slim.empty() && !tall.empty());
    CHECK(dark(flat, 64 + 20, 48) && dark(flat, 64, 48 + 8) && !dark(flat, 64, 48 + 18));
    CHECK(dark(slim, 64, 48 + 17) && dark(slim, 64 + 8, 48) && !dark(slim, 64 + 18, 48));
    CHECK(dark(tall, 64, 4) && !dark(tall, 64, 20));   // its middle is outside of the picture
    // The depth of a shape swings with its width: what is in front of its middle goes back, and looks smaller.
    const auto deep = [&](float wide) {
        Effect s = Effect(0, 2, -5, 2).color(0, 0, 0);
        s.mesh = std::make_shared<own::ParticleMesh>();
        s.mesh->radius = 1.7f;
        for (const auto& [x, y] : {std::pair{-0.5f, -0.5f}, {0.5f, -0.5f}, {0.5f, 0.5f}, {-0.5f, -0.5f}, {0.5f, 0.5f}, {-0.5f, 0.5f}})
            s.mesh->triangles.push_back({{x, y, 1.5f}, {0, 0, 1}, {0, 0}, {255, 255, 255, 255}});
        s.kind.look.facing = Facing::PlaneXY;
        s.kind.look.flags |= Look::kWaveSize;
        s.kind.look.wave = own::ParticleWave::Sine;
        s.kind.look.wave_period = s.kind.look.wave_high[1] = 1e9f;
        s.kind.look.wave_amount = wide;
        return w.show(with(e, {s}), 10, 0.05f);
    };
    const std::vector<uint8_t> even = deep(0), deeper = deep(0.5f);
    REQUIRE(!even.empty() && !deeper.empty());
    CHECK(dark(even, 64, 48 + 22) && dark(deeper, 64, 48 + 12) && !dark(deeper, 64, 48 + 16));   // 24 and 13.7 high: 1 in 2 and in 3.5 meters
    // In the course of time: what does not swing stays as high as it is, whatever its numbers say, and what swings in one way stays a square.
    for (const float time : {1.0f, 5.0f, 9.0f})
        for (const bool swings : {false, true}) {
            Effect s = Effect(0, 2, -5, 4).color(0, 0, 0);
            s.emitter.time = time;
            s.kind.look.wave = own::ParticleWave::Sine;
            if (swings) s.kind.look.flags |= Look::kWaveSize;
            s.kind.look.wave_amount = s.kind.look.wave_high[0] = swings ? 0.5f : 1.0f;
            s.kind.look.wave_period = s.kind.look.wave_high[1] = 20;
            const std::vector<uint8_t> px = w.show(with(e, {s}), 10, 0.05f);
            REQUIRE(!px.empty());
            const float half = 0.4f * (swings ? 1 - 0.5f * (0.5f + 0.5f * std::cos(2 * 3.14159265f * time / 20)) : 1.0f), wide = 64 * half, high = 48 * half;
            CHECK(dark(px, static_cast<uint32_t>(64 + wide - 2), 48) && !dark(px, static_cast<uint32_t>(64 + wide + 2), 48));
            CHECK(dark(px, 64, static_cast<uint32_t>(48 + high - 2)) && !dark(px, 64, static_cast<uint32_t>(48 + high + 2)));
        }
}

NXTEST(particles_reflect_light) {
    Rig r;
    REQUIRE(r.make());
    World w(r);
    REQUIRE(w.ok);
    own::Effects e = even_sky();
    static VkImageView sideways, upwards, halves;
    static VkSampler sampler;
    VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sampler = own::make_sampler(r.dev->device(), si);
    REQUIRE(sampler != VK_NULL_HANDLE);
    sideways = r.paint([](uint32_t, uint32_t) { return Rgb{1, 0, 0}; }, 8, 8).view;   // a normal that leans over to the tangent
    upwards = r.paint([](uint32_t, uint32_t) { return Rgb{0, 1, 0}; }, 8, 8).view;    // and one to the third axis
    halves = r.paint([](uint32_t x, uint32_t) { return x < 4 ? Rgb{0, 1, 0, 0.25f} : Rgb{1, 0, 0, 0.25f}; }, 8, 8).view;   // that one, then the other
    w.texture = [](uint64_t handle) {
        return handle == 7 ? own::Picture{sideways, sampler, 1} : handle == 8 ? own::Picture{upwards, sampler, 1} : handle == 9 ? own::Picture{halves, sampler, 1} : own::Picture{};
    };
    // A mesh that shows the camera its front or its back, with nothing but the sun.
    std::function<void(own::Light&)> other;
    float wall = 0.05f;
    int pixel[2] = {80, 60};
    const auto seen = [&](float normal, std::array<float, 3> sun, const std::function<void(Effect&)>& more = {}) {
        auto light = std::make_shared<own::Light>();
        std::copy_n(sun.data(), 3, light->sun_direction);
        for (int i = 0; i < 3; ++i) {
            light->sun_color[i] = 3;
            light->sky_color[i] = light->ground_color[i] = 0;
        }
        if (other) other(*light);
        w.light = light;
        Effect f = Effect(0, 2, -5, 8);
        f.mesh = std::make_shared<own::ParticleMesh>();
        f.mesh->radius = 0.7072f;
        for (const auto& [x, y] : {std::pair{-0.5f, -0.5f}, {0.5f, -0.5f}, {0.5f, 0.5f}}) {
            own::ParticleMesh::Vertex v = {{x, y, 0}, {0, 0, normal}, {0, 0}, {255, 255, 255, 255}};
            v.tangent[0] = v.tangent[3] = 127;
            f.mesh->triangles.push_back(v);
        }
        f.kind.look.facing = own::ParticleFacing::PlaneXY;
        f.kind.look.flags = Look::kLit;
        if (more) more(f);
        const std::vector<uint8_t> px = w.show(with(e, {f}), 10, wall);
        return px.empty() ? -1 : int(at(px, pixel[0], pixel[1])[1]);
    };
    const int full = seen(1, {0, 0, 1});
    CHECK(full > 100);
    CHECK(near(seen(1, {0, 0, -1}), 0, 2));
    CHECK(near(seen(-1, {0, 0, -1}), static_cast<float>(full), 2) && near(seen(-1, {0, 0, 1}), 0, 2));   // its own normal, whoever looks
    // The second texture bends the normal and gives no colour.
    const auto bent = [](Effect& f) {
        f.kind.map[1] = 7;
        f.kind.look.pictures = 2;
        f.kind.look.flags |= Look::kNormalMap;
    };
    CHECK(near(seen(1, {1, 0, 0}), 0, 2) && near(seen(1, {1, 0, 0}, bent), static_cast<float>(full), 2));
    CHECK(near(seen(1, {-1, 0, 0}, bent), 0, 2) && near(seen(1, {0, 0, 1}, bent), 0, 2));
    // Where the first texture moves the second, the third bends the normal, and gives neither colour nor alpha. The second gives them. The third lies at a
    // place of its own, in its second half. It would be in the first where the second is, before and after that moved, and if it moved along.
    const auto moved = [](uint64_t second, uint64_t third) {
        return [=](Effect& f) {
            f.kind.map[0] = 7;
            f.kind.map[1] = second;
            f.kind.map[2] = third;
            f.kind.look.pictures = third ? 7 : 3;
            f.kind.look.flags |= Look::kNormalMap | Look::kDistort;
            f.kind.look.distort[0] = 0.45f;
            f.kind.look.picture[2].shift[0] = -0.6f;
        };
    };
    const int green = seen(1, {0, 0, 1}, [](Effect& f) {
        f.kind.map[0] = 8;                    // all green, 7 has none
        f.kind.look.pictures = 1;
    });
    const int by_third = seen(1, {1, 0, 0}, moved(8, 9)), flat = seen(1, {0, 0, 1}, moved(8, 0));
    if (!near(by_third, static_cast<float>(green), 2) || !near(flat, static_cast<float>(green), 2)) std::printf("      %d and %d, not %d\n", by_third, flat, green);
    CHECK(green > 50);
    CHECK(near(by_third, static_cast<float>(green), 2) && near(seen(1, {-1, 0, 0}, moved(8, 9)), 0, 2));
    CHECK(near(seen(1, {1, 0, 0}, moved(7, 9)), 0, 2));   // the second's colour, with no green
    CHECK(near(flat, static_cast<float>(green), 2));      // without the third it is flat, not the second's
    // A square's tangent is its right side, also when it faces the camera.
    const auto square = [&](Effect& f) {
        f.mesh = nullptr;
        f.kind.look.facing = own::ParticleFacing::Screen;
        bent(f);
    };
    CHECK(near(seen(1, {1, 0, 0}, square), static_cast<float>(full), 2) && near(seen(1, {-1, 0, 0}, square), 0, 2));
    // Its size stretches the shape, but neither its normal nor its tangent.
    const auto lean = [](float x, float y, float z) {
        return [=](Effect& f) {
            for (own::ParticleMesh::Vertex& v : f.mesh->triangles) v.normal[0] = 0.6f, v.normal[2] = 0.8f;
            for (int i = 0; i < 3; ++i) f.list[0].size[i] *= std::array{x, y, z}[i];
        };
    };
    const int leaning = seen(1, {1, 0, 0}, lean(1, 1, 1));
    // As much light as a weaker sun gives that shines straight on it.
    const auto weaker = [&](float share) {
        other = [=](own::Light& l) { for (float& v : l.sun_color) v *= share; };
        const int v = seen(1, {0, 0, 1});
        other = nullptr;
        return static_cast<float>(v);
    };
    CHECK(near(leaning, weaker(0.6f), 2) && !near(leaning, weaker(0.5f), 2) && !near(leaning, weaker(0.7f), 2));
    CHECK(near(seen(1, {1, 0, 0}, lean(1, 1, 0.2f)), static_cast<float>(leaning), 2) && near(seen(1, {1, 0, 0}, lean(1, 1, 5)), static_cast<float>(leaning), 2));
    CHECK(near(seen(1, {1, 0, 0}, lean(1, 1, -1)), static_cast<float>(leaning), 2));
    const auto slanted = [&](float z) {                // the texture bends the normal all the way over to a tangent that points half to the camera
        return seen(1, {0, 0, 1}, [&](Effect& f) {
            for (own::ParticleMesh::Vertex& v : f.mesh->triangles) v.tangent[0] = v.tangent[2] = 90;
            f.list[0].size[2] *= z;
            bent(f);
        });
    };
    const int slant = slanted(1);
    CHECK(near(slant, weaker(0.7071f), 2) && !near(slant, weaker(0.6f), 2) && !near(slant, weaker(0.85f), 2));
    CHECK(near(slanted(0.2f), static_cast<float>(slant), 2) && near(slanted(5), static_cast<float>(slant), 2));
    // The texture bends the normal of a mesh that has no tangents along the mesh's own right and up, which turn with it.
    const auto own_axes = [&](uint64_t map, float turn) {
        return [=](Effect& f) {
            for (own::ParticleMesh::Vertex& v : f.mesh->triangles) std::fill_n(v.tangent, 4, int8_t{0});
            bent(f);
            f.kind.map[1] = map;
            f.kind.look.turn = own::ParticleTurn::Z;
            f.list[0].turn[2] = turn;
        };
    };
    const float from_side = static_cast<float>(full);
    CHECK(near(seen(1, {1, 0, 0}, own_axes(7, 0)), from_side, 2) && near(seen(1, {-1, 0, 0}, own_axes(7, 0)), 0, 2) && near(seen(1, {0, 1, 0}, own_axes(7, 0)), 0, 2));
    CHECK(near(seen(1, {0, 1, 0}, own_axes(8, 0)), from_side, 2) && near(seen(1, {0, -1, 0}, own_axes(8, 0)), 0, 2) && near(seen(1, {1, 0, 0}, own_axes(8, 0)), 0, 2));
    pixel[0] = 48;                                     // half a turn: the triangle is on the other side
    pixel[1] = 36;
    CHECK(near(seen(1, {-1, 0, 0}, own_axes(7, 3.14159265f)), from_side, 2) && near(seen(1, {0, -1, 0}, own_axes(8, 3.14159265f)), from_side, 2));
    pixel[0] = 80;
    pixel[1] = 60;
    // The sun behind it shines through, most where one looks at the sun.
    const auto through = [&](float amount, float power) {
        return seen(1, {0, 0, -1}, [&](Effect& f) {
            f.kind.look.through = amount;
            f.kind.look.through_power = power;
        });
    };
    const int thin = through(1, 1), thick = through(0.25f, 1), narrow = through(1, 30);
    CHECK(thin > thick + 20 && thick > 20 && narrow < thin - 20);
    CHECK(near(seen(1, {0, 0, 1}, [](Effect& f) { f.kind.look.through = 1; }), static_cast<float>(full), 2));

    // Each kind of light by itself.
    const auto lit = [&](float normal, std::array<float, 3> sun, uint32_t more, const std::function<void(Effect&)>& look = {}) {
        return seen(normal, sun, [&](Effect& f) {
            f.kind.look.more = more;
            if (look) look(f);
        });
    };
    // The wall stands between it and the sun. Its shadow darkens only those that ask for it, and as much as they say.
    wall = 5;
    const int free = lit(-1, {0, 0, -1}, 0), dark = lit(-1, {0, 0, -1}, Look::kSunShadow), half = lit(-1, {0, 0, -1}, Look::kSunShadow, [](Effect& f) { f.kind.look.shadow = 0.5f; });
    CHECK(near(free, static_cast<float>(full), 2) && near(dark, 0, 2) && half > 40 && half < full - 10);
    CHECK(near(lit(1, {0, 0, -1}, Look::kSunShadow, [](Effect& f) { f.kind.look.through = 1; }), 0, 2));   // what shines through it too
    CHECK(near(lit(1, {0, 0, -1}, 0, [](Effect& f) { f.kind.look.through = 1; }), static_cast<float>(thin), 2));
    wall = 0.05f;
    CHECK(near(lit(-1, {0, 0, -1}, Look::kSunShadow), static_cast<float>(full), 2));
    // Some take the shadow at their corners, spread it over themselves and then multiply it with itself. A post shades only a corner, from
    // which this pixel has 0.324 of what it is, and then only the pixel.
    for (const uint32_t more : {uint32_t{Look::kSunShadow}, uint32_t{Look::kSunShadow | Look::kShadowTwice}}) {
        const bool corners = more & Look::kShadowTwice;
        w.posts = {{8, 0.5f, -0.5f, 0.1f, 0.1f}};
        const int corner = lit(-1, {0, 0, -1}, more);
        w.posts = {{8, 0.161f, -0.163f, 0.05f, 0.05f}};
        const int middle = lit(-1, {0, 0, -1}, more);
        w.posts.clear();
        std::printf("      shadow of %s: %d with the corner in the shade, %d with the middle, %d without\n", corners ? "the corners" : "the pixel", corner, middle, full);
        CHECK(near(corner, corners ? weaker(0.676f * 0.676f) : static_cast<float>(full), 3) && near(middle, corners ? static_cast<float>(full) : 0, 2));
    }
    // An even sun reaches it whichever way it is turned.
    CHECK(near(lit(1, {0, 0, -1}, Look::kEvenSun), static_cast<float>(full), 2) && near(lit(-1, {0, 0, -1}, Look::kEvenSun), static_cast<float>(full), 2));
    CHECK(near(lit(1, {1, 0, 0}, Look::kEvenSun), static_cast<float>(full), 2));
    // Clouds cannot be made here without a picture of them. The colour of shaded places comes with the shadow.
    other = [](own::Light& l) { std::fill_n(l.shadow_tint, 3, 1.0f); };
    CHECK(near(lit(1, {0, 0, -1}, 0), 0, 2) && near(lit(1, {0, 0, -1}, Look::kSunShadow), static_cast<float>(full), 2));
    // Land in a light of its own takes the sun's place, for those that take part. Texture 8 has no red and all of the green.
    const auto on_land = [&](float strength, float tint, float color = 0.5f) {
        return [=](own::Light& l) {
            own::LandLight& land = l.land;
            land.mask = 8;
            land.scale[0] = land.scale[1] = 0.1f;
            land.strength[strength > 0 ? 1 : 0] = std::abs(strength);
            land.way[2] = 1;
            std::fill_n(land.color, 3, color * own::kDomePi / 144);
            land.tint_strength = tint;
            if (tint > 0) std::fill_n(l.shadow_tint, 3, 1.0f);
        };
    };
    other = [](own::Light& l) { std::fill_n(l.sun_color, 3, 0.5f); };
    const int plain = seen(1, {0, 0, 1});
    CHECK(plain > 60 && plain < full - 20);
    other = on_land(-1, 0);
    CHECK(near(lit(1, {0, 0, -1}, Look::kOnLand), static_cast<float>(plain), 2) && near(lit(1, {0, 0, -1}, 0), 0, 2));
    CHECK(near(lit(-1, {0, 0, -1}, Look::kOnLand), 0, 2) && near(lit(-1, {0, 0, -1}, 0), static_cast<float>(full), 2));
    other = on_land(1, 0);                                              // this channel says that the land is free
    CHECK(near(lit(1, {0, 0, -1}, Look::kOnLand), 0, 2) && near(lit(-1, {0, 0, -1}, Look::kOnLand), static_cast<float>(full), 2));
    // At any exposure alike. Its shade has the ordinary shade's colour, here as bright as the light.
    other = on_land(-1, 0);
    e.exposure.fixed *= 0.25f;
    CHECK(near(lit(1, {0, 0, -1}, Look::kOnLand), static_cast<float>(plain), 2));
    e.exposure.fixed *= 4;
    other = on_land(-1, 1);
    CHECK(near(lit(-1, {0, 0, -1}, Look::kOnLand), static_cast<float>(plain), 2));
    // The sun's shadow is this light's too.
    wall = 5;
    other = on_land(-1, 0);
    CHECK(near(lit(1, {0, 0, -1}, Look::kOnLand | Look::kSunShadow), 0, 2) && near(lit(1, {0, 0, -1}, Look::kOnLand), static_cast<float>(plain), 2));
    wall = 0.05f;
    // A lamp before it.
    other = [](own::Light& l) {
        own::LocalLight lamp;
        lamp.position[1] = 2;
        lamp.position[2] = -3;
        lamp.radius = 20;
        std::fill_n(lamp.color, 3, 20.0f);
        l.local = {lamp};
    };
    CHECK(near(lit(1, {0, 0, -1}, 0), 0, 2) && lit(1, {0, 0, -1}, Look::kLamps) > 40);
    // One behind it shines through what lets the sun through, as the scene says and whatever the effect's own power is. Not a rectangle.
    const auto behind = [&](own::LocalKind kind, float x, float power, float amount) {
        other = [=](own::Light& l) {
            std::fill_n(l.sun_color, 3, 0.0f);
            l.through_power = power;
            own::LocalLight lamp;
            lamp.kind = kind;
            lamp.position[0] = x;
            lamp.position[1] = 2;
            lamp.position[2] = -8;
            lamp.radius = 20;
            lamp.direction[2] = 1;
            lamp.right[0] = 1;
            lamp.half_width = lamp.half_height = 1;
            std::fill_n(lamp.color, 3, 20.0f);
            l.local = {lamp};
        };
        return lit(1, {0, 0, 1}, Look::kLamps, [&](Effect& f) {
            f.kind.look.through = amount;
            f.kind.look.through_power = 50;
        });
    };
    using Kind = own::LocalKind;
    const int whole = behind(Kind::Point, 0, 1, 1), aside = behind(Kind::Point, 5, 1, 1), aside_narrow = behind(Kind::Point, 5, 8, 1);
    std::printf("      a lamp behind: %d, less of it %d, from the side %d and narrower %d\n", whole, behind(Kind::Point, 0, 1, 0.2f), aside, aside_narrow);
    CHECK(whole > 60 && behind(Kind::Point, 0, 1, 0.2f) < whole - 20 && near(behind(Kind::Point, 0, 1, 0), 0, 2));
    CHECK(aside > 20 && aside_narrow < aside - 10 && near(behind(Kind::Rectangle, 0, 1, 1), 0, 2));
    // One that is given by the exposure looks the same at any, 100 x 1.44 / pi for each 1 of its colour.
    for (const float exposure : {1.0f, 8.0f}) {
        behind(Kind::Point, 0, 1, 1);
        const auto lamp = other;
        other = [=](own::Light& l) {
            lamp(l);
            l.local[0].relative = 1;
            std::fill_n(l.local[0].color, 3, 20.0f / 45.8366f);
        };
        e.exposure.fixed = exposure;
        CHECK(near(lit(1, {0, 0, 1}, Look::kLamps, [&](Effect& f) { f.kind.look.through = 1; }), static_cast<float>(whole), 2));
    }
    e.exposure.fixed = 1;
    // A small lamp in a corner lights the same place of an effect in the later, smaller picture, from before it and through it.
    const auto corner = [&](own::ParticlePass pass, float z, float x, float y) {
        other = [=](own::Light& l) {
            std::fill_n(l.sun_color, 3, 0.0f);
            own::LocalLight lamp;
            lamp.position[0] = x;
            lamp.position[1] = 2 + y;
            lamp.position[2] = z;
            lamp.radius = 1.5f;
            std::fill_n(lamp.color, 3, 20.0f);
            l.local = {lamp};
        };
        const int before = pixel[0], under = pixel[1];
        pixel[0] = 64 + static_cast<int>(x * 12.8f);
        pixel[1] = 48 - static_cast<int>(y * 12.8f);
        const int light = lit(1, {0, 0, 1}, Look::kLamps, [&](Effect& f) {
            f.mesh = nullptr;
            f.kind.look.facing = own::ParticleFacing::Screen;
            f.list[0].size[0] = f.list[0].size[1] = 14;
            f.kind.look.through = 1;
            f.emitter.pass = pass;
        });
        pixel[0] = before;
        pixel[1] = under;
        return light;
    };
    using Pass = own::ParticlePass;
    for (const float z : {-4.4f, -5.6f})
        for (const auto& [x, y] : {std::pair{4.2f, -3.0f}, {4.2f, 3.0f}, {-4.2f, -3.0f}}) {
            const int normal = corner(Pass::Normal, z, x, y);
            CHECK(normal > 40 && near(corner(Pass::Late, z, x, y), static_cast<float>(normal), 6));
        }
    // What it mirrors: a metal shows nothing else.
    const auto metal = [&](std::array<float, 3> sun, uint32_t more, float roughness) {
        return lit(1, sun, more, [&](Effect& f) {
            f.kind.look.metal = 1;
            f.kind.look.roughness = roughness;
        });
    };
    other = [](own::Light& l) { l.sun_mirror = 1; };
    CHECK(near(metal({0, 0, 1}, Look::kMirrorsAround, 0.5f), 0, 2) && metal({0, 0, 1}, Look::kMirrorsSun, 0.7f) > 40);
    CHECK(near(metal({0, 0, -1}, Look::kMirrorsSun, 0.7f), 0, 2));
    other = [](own::Light& l) {
        std::fill_n(l.sky_color, 3, 1.0f);
        std::fill_n(l.ground_color, 3, 1.0f);
    };
    const int around = lit(1, {0, 0, -1}, 0);
    CHECK(around > 40 && near(lit(1, {0, 0, -1}, Look::kRooms), static_cast<float>(around), 1));          // there are none
    const int mirrored = metal({0, 0, -1}, Look::kMirrorsAround, 0.5f);
    CHECK(near(metal({0, 0, -1}, 0, 0.5f), 0, 2) && mirrored > 40);
    // The place's own weights of the two, all of the first here, and the sky where there is no picture of the surroundings.
    other = [](own::Light& l) {
        std::fill_n(l.sky_color, 3, 2.0f);
        auto dome = std::make_shared<own::Dome>();
        for (size_t i = 0; i < dome->rg.size(); i += 2) dome->rg[i] = 255;
        l.dome = dome;
    };
    const int weighed = lit(1, {0, 0, -1}, 0);
    CHECK(weighed > around + 15 && near(lit(1, {0, 0, -1}, Look::kRooms), static_cast<float>(weighed), 1));
    CHECK(metal({0, 0, -1}, Look::kMirrorsAround, 0.5f) > mirrored + 10);
    other = [](own::Light& l) {
        l.environment = true;
        l.open_sky = 2 / (3.14159265f * 200);                          // the sky is 200, and half of it counts for what looks to the side
    };
    CHECK(near(lit(1, {0, 0, -1}, 0), static_cast<float>(around), 2) && near(lit(1, {0, 0, -1}, Look::kRooms), static_cast<float>(around), 2));
    // The metal is seen from above here, so it mirrors what is a little below: less of the sky than half. mirror_way() in mirror.glsl, at a roughness of 0.5.
    const int open = metal({0, 0, -1}, Look::kMirrorsAround, 0.5f);
    const float to_side = (static_cast<float>(pixel[0]) + 0.5f - 64) / 12.8f, below = (static_cast<float>(pixel[1]) + 0.5f - 48) / 9.6f;
    const float bent_way = 0.75f * (std::sqrt(0.75f) + 0.25f), length = std::sqrt(to_side * to_side + below * below + 25);
    const float across[2] = {-to_side / length * -bent_way, -below / length * bent_way}, ahead = 1 - bent_way + 5 / length * bent_way;
    const float up = across[1] / std::sqrt(across[0] * across[0] + across[1] * across[1] + ahead * ahead);
    other = [=](own::Light& l) {
        std::fill_n(l.sky_color, 3, 1 + up);
        std::fill_n(l.ground_color, 3, 1 + up);
    };
    const int as_much = metal({0, 0, -1}, Look::kMirrorsAround, 0.5f);
    std::printf("      a metal under an open sky: %d, expected %d, if it looked straight to the side %d\n", open, as_much, mirrored);
    CHECK(near(open, static_cast<float>(as_much), 1) && open < mirrored);

    // The scene's fog, on those that ask for it: as much as on a wall that is as far away and as dark.
    other = {};
    const own::Effects clear = e;
    for (const bool by_height : {false, true}) {
        e = clear;
        if (by_height) {
            e.height_fog.ramp = in_scene(own::Ramp{{0, 0.4f, 0}, {0, 0.4f, 0}});
            e.height_fog.full = -2;
            e.height_fog.none = 4;
            e.height_fog.start = 1;
            e.height_fog.end = 9;
            for (size_t i = 0; i < e.height_fog.curve.size(); ++i) e.height_fog.curve[i] = static_cast<float>(i) / 31.0f;
        } else {
            e.fog.ramp = in_scene(own::Ramp{{0, 0.4f, 0}, {0, 0.4f, 0}});
            e.fog.start = 1;
            e.fog.end = 12;
        }
        CHECK(near(lit(1, {0, 0, -1}, 0), 0, 2));                      // which also leaves the light for the wall
        const std::vector<uint8_t> px = w.show(e, 5, 3);
        REQUIRE(!px.empty());
        const int wall_there = at(px, pixel[0], pixel[1])[1];
        CHECK(wall_there > 30 && wall_there < shown_light(0.4f * 3.14159265f, e) - 15);
        CHECK(near(lit(1, {0, 0, -1}, Look::kFog), static_cast<float>(wall_there), 2));
        const int without = lit(1, {0, 0, 1}, 0), fogged = lit(1, {0, 0, 1}, Look::kFog);
        const auto light_of = [&](int v) {                             // that is shown so
            float low = 0, high = 100;
            for (int i = 0; i < 40; ++i) (shown_light(0.5f * (low + high), e) < static_cast<float>(v) ? low : high) = 0.5f * (low + high);
            return 0.5f * (low + high);
        };
        const float share = light_of(wall_there) / (0.4f * 3.14159265f), mixed = shown_light(light_of(full) * (1 - share) + light_of(wall_there), e);
        std::printf("      in the sun without fog %d (%d before), in it %d, expected %.1f; %.2f of the light is the fog's\n", without, full, fogged, mixed, share);
        CHECK(near(without, static_cast<float>(full), 2) && near(fogged, mixed, 2));
        // One in less sun is not as near to white: there the fog's share is plain to see.
        other = [](own::Light& l) { std::fill_n(l.sun_color, 3, 0.4f); };
        const int dim = lit(1, {0, 0, 1}, 0), dim_fogged = lit(1, {0, 0, 1}, Look::kFog);
        const float dim_mixed = shown_light(light_of(dim) * (1 - share) + light_of(wall_there), e);
        other = {};
        std::printf("      in less sun %d, in fog %d, expected %.1f\n", dim, dim_fogged, dim_mixed);
        CHECK(near(dim_fogged, dim_mixed, 2) && dim_fogged > dim + 10);
    }
    e = clear;
    CHECK(near(lit(1, {0, 0, 1}, Look::kFog), static_cast<float>(full), 2));   // the scene has none
    r.dev->wait_idle();
    w.own.shutdown();
    own::drop(r.dev->device(), sampler);
}

// Lit effects in thick fog near and far, by distance, by height and both: as much as on something solid at the same place, and once.
NXTEST(particles_in_thick_fog) {
    Rig r;
    REQUIRE(r.make());
    World w(r);
    REQUIRE(w.ok);
    const own::Effects clear = even_sky();
    const auto light = [](float sun) {
        auto l = std::make_shared<own::Light>();
        for (int i = 0; i < 3; ++i) {
            l->sun_direction[i] = i == 2 ? 1.0f : 0.0f;
            l->sun_color[i] = sun;
            l->sky_color[i] = l->ground_color[i] = 0;
        }
        return l;
    };
    using Pixel = std::array<int, 3>;
    const auto pixel = [](const std::vector<uint8_t>& px) {
        Pixel p = {-1, -1, -1};
        if (!px.empty()) std::copy_n(at(px, 80, 60), 3, p.begin());
        return p;
    };
    const auto wall = [&](const own::Effects& e, float far) {
        w.light = light(0);
        return pixel(w.show(e, far, 0.7f * far));
    };
    const auto effect = [&](const own::Effects& e, float far, float sun, uint32_t flags, uint32_t more) {
        w.light = light(sun);
        Effect f(0, 2, -far, 1.4f * far);
        f.mesh = std::make_shared<own::ParticleMesh>();
        f.mesh->radius = 0.7072f;
        for (const auto& [x, y] : {std::pair{-0.5f, -0.5f}, {0.5f, -0.5f}, {0.5f, 0.5f}}) f.mesh->triangles.push_back({{x, y, 0}, {0, 0, 1}, {0, 0}, {255, 255, 255, 255}});
        f.kind.look.facing = own::ParticleFacing::PlaneXY;
        f.kind.look.flags = flags;
        f.kind.look.more = more;
        if (!flags) f.color(0.2f, 0.2f, 0.2f);
        return pixel(w.show(with(e, {f}), 1.2f * far, 0.02f));
    };
    const auto same = [](const Pixel& a, const Pixel& b, int most) { return a[0] >= 0 && b[0] >= 0 && std::abs(a[0] - b[0]) <= most && std::abs(a[1] - b[1]) <= most && std::abs(a[2] - b[2]) <= most; };
    for (const int which : {1, 2, 3}) {               // by distance, by height, both
        own::Effects e = clear;
        if (which & 1) {
            e.fog.ramp = in_scene(own::Ramp{{0, 0.4f, 0}, {0, 0.4f, 0}});
            e.fog.start = 0;
            e.fog.end = 12;
        }
        if (which & 2) {
            e.height_fog.ramp = in_scene(own::Ramp{{0, 0, 0.4f}, {0, 0, 0.4f}});
            e.height_fog.full = -20;                    // the pixel looks down a little: at 40 m it is 8.4 m below 0
            e.height_fog.none = 6;
            e.height_fog.end = 20;
            for (size_t i = 0; i < e.height_fog.curve.size(); ++i) e.height_fog.curve[i] = static_cast<float>(i) / 31.0f;
        }
        for (const float far : {2.0f, 5.0f, 40.0f}) {
            const Pixel solid = wall(e, far), dark = effect(e, far, 0, Look::kLit, Look::kFog), bright = effect(e, far, 3, Look::kLit, Look::kFog), free = effect(e, far, 3, Look::kLit, 0),
                        own_light = effect(e, far, 0, 0, 0);
            std::printf("      fog %d at %2.0f m: solid %d %d %d, effect %d %d %d, in the sun %d %d %d, without its bit %d %d %d\n", which, far, solid[0], solid[1], solid[2], dark[0], dark[1], dark[2], bright[0], bright[1],
                        bright[2], free[0], free[1], free[2]);
            CHECK(same(dark, solid, 2) && solid[1] + solid[2] > 20);
            CHECK(same(free, effect(clear, far, 3, Look::kLit, Look::kFog), 1) && same(own_light, effect(clear, far, 0, 0, 0), 1));   // without the bit, or by its own light: as in clear air
            if (which & 1 && far > 12) CHECK(same(bright, solid, 2));  // nothing of it is left to see
            else CHECK(bright[0] > solid[0] + 30 && bright[0] < free[0]);
        }
    }
    // Air of its own in a box is only for what is solid, as in the game.
    own::Effects e = clear, boxed;
    e.fog.ramp = in_scene(own::Ramp{{0, 0.4f, 0}, {0, 0.4f, 0}});
    e.fog.end = 12;
    boxed = e;
    boxed.fog.box = {true, {0, 0, 0}, {100, 100, 100}, {1, 1, 1}, 0, 12, 1, {200, 0, 0}};
    const Pixel solid = wall(e, 5), solid_boxed = wall(boxed, 5), dark = effect(boxed, 5, 0, Look::kLit, Look::kFog);
    std::printf("      in a box: solid %d %d %d, without the box %d %d %d, effect %d %d %d\n", solid_boxed[0], solid_boxed[1], solid_boxed[2], solid[0], solid[1], solid[2], dark[0], dark[1], dark[2]);
    CHECK(same(dark, solid, 2) && !same(solid_boxed, solid, 20));
}

// Those that ours moves from frame to frame (own_particle_motion.h, which has tests of its own) are drawn where they have come to.
NXTEST(particles_that_go_on) {
    Rig r;
    REQUIRE(r.make());
    World w(r);
    REQUIRE(w.ok);
    const own::Effects e = even_sky();
    using Follow = own::ParticleForces::Follow;
    struct { Follow follow; bool stretched, faces, tinted = false; } cases[] = {{Follow::Emitter, false, false, true}, {Follow::Nothing, false, false, true},
                                                                {Follow::Emitter, false, false}, {Follow::Emitter, true, true}, {Follow::Emitter, false, true},
                                                                {Follow::Nothing, false, false}, {Follow::EmitterPlace, false, false}};
    for (const auto& c : cases) {
        Effect f = Effect(-2, 2, -5, 0.5f).color(0, 0, 0);
        f.add(1, 2, -5, 0.5f);
        f.emitter.step = 0.5f;
        if (c.faces) f.kind.look.facing = own::ParticleFacing::Velocity;
        if (c.stretched) f.kind.look.stretch = 1;
        if (c.tinted) f.color(0.8f, 0.6f, 0.4f).tints = {{0.25f, 1, 0, 1}, {0, 0.5f, 2, 1}};
        // As the game would give them: moved by 1 along x, and as long as that way.
        Effect moved = f;
        for (own::Particle& p : moved.list) p.place[0] += 1;
        for (own::Particle& p : moved.list) p.velocity[0] = 2;
        const own::Effects there = with(e, {moved});
        // Or where they were, with what moves them.
        auto forces = std::make_shared<own::ParticleForces>();
        forces->which = own::ParticleForces::kDrift;
        forces->drift.way[0] = 2;
        forces->follow = c.follow;
        f.kind.forces = forces;
        const own::ParticleAxes shifted = {1, 0, 0, 0, 0, 1, 0, 0.5f, 0, 0, 1, 0}, plain = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
        std::vector<own::Particle> born = std::exchange(f.list, {});
        const std::vector<own::ParticleTint> tints = std::exchange(f.tints, {});
        own::Effects ours = with(e, {f});
        auto all = std::make_shared<own::Particles>(*ours.particles);
        std::copy_n(born[0].place, 3, all->sets[0].place);
        for (uint32_t i = 0; i < 2; ++i) {
            own::ParticleBirth& b = all->births.emplace_back();
            b.particle = born[i];
            std::copy_n(born[i].velocity, 3, b.way);
            b.number = i;
            b.at = 3 * i;                              // with holes between
            b.from = 5;
            b.axes = c.follow == Follow::Nothing ? shifted : plain;
            if (c.tinted) b.tint = tints[i];
            if (c.follow == Follow::Nothing) b.particle.place[1] -= 0.5f;   // its axes from its birth put it back
            if (c.follow == Follow::EmitterPlace) b.axes[3] = 50;           // where it was then does not matter
        }
        own::ParticleMove& m = all->moves.emplace_back();
        m.particles = std::make_shared<own::MovedParticles>();
        m.time = 5;
        m.step = 0.5f;
        m.born = m.count = 2;
        m.tinted = c.tinted;
        all->emitters[0].move = 0;
        ours.particles = all;
        const auto a = w.show(there, 10, 0.05f), b = w.show(ours, 10, 0.05f), none = w.show(e, 10, 0.05f);
        REQUIRE(!a.empty() && !b.empty() && !none.empty());
        CHECK(a != none);
        size_t other = 0;
        for (size_t i = 0; i < a.size(); ++i) other += !near(a[i], b[i], 1);
        CHECK_EQ(other, size_t{0});
        CHECK(m.particles->taken == 2 && m.particles->particles.size() == 4);
    }
}

NXTEST(particles_bands) {
    Rig r;
    REQUIRE(r.make());
    World w(r);
    REQUIRE(w.ok);
    own::Effects e = even_sky();
    e.tone.wide = false;
    static VkImageView halves;
    static VkSampler sampler;
    VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sampler = own::make_sampler(r.dev->device(), si);
    REQUIRE(sampler != VK_NULL_HANDLE);
    halves = r.paint([](uint32_t x, uint32_t) { return x < 32 ? Rgb{0, 0, 0} : Rgb{1, 1, 1}; }, 64, 64).view;
    w.texture = [](uint64_t handle) { return handle == 7 ? own::Picture{halves, sampler, 1} : own::Picture{}; };
    // A red band from (0, 1, -4) to (2, 1, -4), one wide: from 64 to 96 across the picture and from 54 to 66 down.
    using F = own::BandFacing;
    struct Made {
        own::BandLook look;
        std::array<float, 3> axis = {0, 0, 1}, side = {-1, 0, 0};
        float x = 0;
        uint64_t map = 0;
        float width = 1, color = 1, turn = 0;
        uint32_t side_shown = 0;
        bool walls = false;                            // a second time, where something hides it
    };
    const auto show = [&](const Made& m) {
        own::Effects all = with(e, {Effect(0, 2, -5, 1).color(1, 0, 0)});
        auto p = std::make_shared<own::Particles>(*all.particles);
        auto kind = std::make_shared<own::ParticleKind>(*p->kinds[0]);
        kind->band = m.look;
        kind->look.color_scale = 0.1f;                 // the band's colour has it already
        kind->look.keys[0] = 2;                        // and its key, which is black here
        kind->look.by_chance = 1;
        kind->look.side = m.side_shown;
        kind->map[0] = m.map;
        kind->look.pictures = m.map ? 1 : 0;
        kind->look.picture[0].turn = m.turn;
        p->kinds[0] = kind;
        p->emitters[0].count = 0;
        p->emitters[0].bands = 1;
        own::ParticleBand b;
        b.count = 3;
        b.color[0][0] = m.color;
        std::copy_n(m.axis.data(), 3, b.axis);
        p->bands = {b};
        for (int i = 0; i < 3; ++i) {
            const float t = static_cast<float>(i) / 2;
            p->band_points.push_back({{m.x + 2 * t, 1, -4}, m.width, {-0.3f, 0, 0}, static_cast<float>(i), {m.side[0], m.side[1], m.side[2]}, 0, {t, t, t}, 0});
        }
        if (m.walls) {
            auto hidden = std::make_shared<own::ParticleKind>(*kind);
            hidden->look.more |= Look::kThroughWalls;
            hidden->look.test = own::ParticleTest::FartherOrSame;
            p->kinds.push_back(hidden);
            p->emitters.push_back(p->emitters[0]);
            p->emitters[1].kind = 1;
        }
        all.particles = p;
        return w.show(all, 10, 0.05f);
    };
    const auto red = [](const std::vector<uint8_t>& px, uint32_t x, uint32_t y) { return !px.empty() && at(px, x, y)[0] > 150 && at(px, x, y)[1] < 60; };
    // More particles than are drawn at all, before it: they do not take its place. Each has axes of its own.
    {
        Effect dust(-3, 1, -9, 0.05f);
        dust.list.resize((1u << 16) + 100, dust.list[0]);
        for (own::Particle& p : dust.list) p.axes = 0;
        own::Effects all = with(e, {dust});
        auto p = std::make_shared<own::Particles>(*all.particles);
        p->axes = {p->emitters[0].axes};
        p->emitters.push_back(p->emitters[0]);
        p->emitters.push_back(p->emitters[0]);
        auto kind = std::make_shared<own::ParticleKind>(*p->kinds[0]);
        p->kinds.push_back(kind);
        p->emitters[2].kind = 1;
        p->emitters[2].count = 0;
        p->emitters[2].bands = 1;
        p->emitters[2].pass = own::ParticlePass::Cursor;
        p->emitters[2].color[0][1] = p->emitters[2].color[0][2] = 0;
        own::ParticleBand b;
        b.count = 2;
        b.axis[2] = 1;
        p->bands = {b};
        for (const float x : {0.0f, 2.0f}) p->band_points.push_back({{x, 1, -4}, 1, {-0.3f, 0, 0}, x / 2, {-1, 0, 0}, 0, {x / 2, x / 2, x / 2}, 0});
        all.particles = p;
        CHECK(red(w.show(all, 10, 0.05f), 80, 60));
    }
    const auto whole = [&](const Made& m) {
        const std::vector<uint8_t> px = show(m);
        return red(px, 80, 60) && red(px, 66, 56) && red(px, 94, 64) && !red(px, 80, 51) && !red(px, 80, 69) && !red(px, 61, 60) && !red(px, 99, 60);
    };
    const auto none = [&](const Made& m) {             // or seen from its edge
        const std::vector<uint8_t> px = show(m);
        return !px.empty() && !red(px, 80, 56) && !red(px, 70, 64) && !red(px, 90, 57);
    };
    CHECK(whole({}));
    CHECK(none({.x = 30}));
    CHECK(whole({.walls = true}));                     // both have room
    // Which way it is wide, and the second time at right angles to that.
    CHECK(whole({.look = {F::Eye}}) && none({.look = {F::Eye}, .side = {0, 1, 0}}));
    CHECK(whole({.look = {F::Eye, true}}));
    CHECK(whole({.look = {F::Axis}}) && none({.look = {F::Axis}, .axis = {0, 1, 0}}) && whole({.look = {F::Axis, true}, .axis = {0, 1, 0}}));
    CHECK(none({.look = {F::AxisAcross}}) && whole({.look = {F::AxisAcross}, .axis = {0, 1, 0}}) && whole({.look = {F::AxisAcross, true}}));
    CHECK(whole({.look = {F::Flat}, .side = {0, 1, 0}}));
    // Those that turn to the camera show their front.
    CHECK(whole({.side_shown = 1}) && none({.side_shown = 2}));
    // Both ends: the alpha goes from one to the other, and so does the width.
    std::vector<uint8_t> px = show({.look = {F::Picture, false, {1, 0}}});
    REQUIRE(!px.empty());
    CHECK(at(px, 66, 60)[1] < 40 && at(px, 94, 60)[1] > at(px, 80, 60)[1] + 20 && at(px, 80, 60)[1] > at(px, 66, 60)[1] + 20);
    px = show({.look = {F::Picture, false, {1, 1}, {1, 0.2f}}});
    CHECK(red(px, 66, 56) && red(px, 93, 60) && !red(px, 93, 56) && !red(px, 93, 64));
    // The texture begins at the upper edge here, and the band's own colour counts.
    px = show({.map = 7});
    CHECK(!red(px, 80, 56) && red(px, 80, 64));
    px = show({.map = 7, .turn = 3.14159265f / 2});    // a quarter to one side and to the other
    CHECK(red(px, 70, 56) && red(px, 70, 64) && !red(px, 90, 56) && !red(px, 90, 64));
    px = show({.map = 7, .turn = -3.14159265f / 2});
    CHECK(!red(px, 70, 56) && !red(px, 70, 64) && red(px, 90, 56) && red(px, 90, 64));
    CHECK(at(show({.color = 0.2f}), 80, 60)[0] < at(show({}), 80, 60)[0] - 50);
    r.dev->wait_idle();
    w.own.shutdown();
    own::drop(r.dev->device(), sampler);
}

// The light behind a weapon: from its root to its tip and along its lines, with the texture turned to that, and over the first pass of particles.
NXTEST(light_sheets) {
    Rig r;
    REQUIRE(r.make());
    World w(r);
    REQUIRE(w.ok);
    own::Effects e = even_sky();
    e.tone.wide = false;
    static VkImageView cells, grey;
    static VkSampler sampler;
    VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.addressModeU = si.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampler = own::make_sampler(r.dev->device(), si);
    REQUIRE(sampler != VK_NULL_HANDLE);
    cells = r.paint([](uint32_t x, uint32_t y) { return y < 32 ? (x < 32 ? Rgb{1, 0, 0} : Rgb{0, 1, 0}) : x < 32 ? Rgb{0, 0, 1} : Rgb{1, 1, 0}; }, 64, 64).view;
    grey = r.paint([](uint32_t, uint32_t) { return Rgb{0.2f, 0.2f, 0.2f}; }, 8, 8).view;
    w.texture = [](uint64_t handle) { return handle == 7 ? own::Picture{cells, sampler, 1} : handle == 8 ? own::Picture{grey, sampler, 1} : own::Picture{}; };
    // 4 wide and 4 high, 5 away. Its root is below, its newest line at the left.
    own::LightSheet sheet;
    sheet.picture = 7;
    for (int i = 0; i < 5; ++i) {
        const float x = static_cast<float>(i) - 2;
        sheet.lines.push_back({{x, 0, -5}, {x, 4, -5}, static_cast<float>(i) / 4});
    }
    sheet.across[0] = 1;
    sheet.across[1] = 0;
    const auto seen = [&](uint32_t x, uint32_t y) {
        w.sheets = {sheet};
        const std::vector<uint8_t> px = w.show(e, 10, 0.05f);
        std::string s;
        for (int i = 0; i < 3 && !px.empty(); ++i) s += at(px, x, y)[i] > 200 ? "rgb"[i] : '-';
        return s;
    };
    CHECK_EQ(seen(45, 36), std::string("r--"));             // v is 0 at the tip
    CHECK_EQ(seen(83, 36), std::string("-g-"));
    CHECK_EQ(seen(45, 60), std::string("--b"));
    CHECK_EQ(seen(83, 60), std::string("rg-"));
    CHECK_EQ(seen(20, 48), std::string("---"));
    std::swap(sheet.across[0], sheet.across[1]);
    CHECK_EQ(seen(45, 36), std::string("--b"));
    // Where it is read from 0.6 to 0.9 all of it shows the lower half.
    sheet.across[0] = 0.9f;
    sheet.across[1] = 0.6f;
    CHECK_EQ(seen(45, 36), std::string("--b"));
    CHECK_EQ(seen(83, 60), std::string("rg-"));
    // It is added, as often as it lies on itself, and shines through by its alpha.
    sheet.picture = 8;
    const auto bright = [&](std::initializer_list<own::LightSheet> all, const own::Effects& with_these) {
        w.sheets = all;
        const std::vector<uint8_t> px = w.show(with_these, 10, 0.05f);
        return px.empty() ? -1 : int{at(px, 64, 48)[1]};
    };
    const int none = bright({}, e), once = bright({sheet}, e);
    sheet.times = 2;
    const int twice = bright({sheet}, e);
    sheet.color[3] = 0.5f;
    const int half = bright({sheet}, e);
    CHECK(none >= 0 && once > none + 20 && twice > once + 10 && near(half, static_cast<float>(once)));
    // A particle of the first pass lies under it, one of the second over it.
    Effect dark(0, 2, -4.5f, 4);
    dark.color(0, 0, 0);
    Effect first = dark;
    first.emitter.pass = own::ParticlePass::Early;
    const int under = bright({sheet}, with(e, {first})), over = bright({sheet}, with(e, {dark}));
    CHECK(under > 60 && over < 5);
    // Behind the wall nothing is seen, and a damaged one is left out.
    for (own::LightSheet::Line& l : sheet.lines) l.root[2] = l.tip[2] = -20;
    w.sheets = {sheet};
    const std::vector<uint8_t> hidden = w.show(e, 10, 4);
    w.sheets.clear();
    const std::vector<uint8_t> wall = w.show(e, 10, 4);
    REQUIRE(!hidden.empty() && !wall.empty());
    CHECK_EQ(at(hidden, 64, 48)[1], at(wall, 64, 48)[1]);
    sheet.lines[2].root[0] = std::numeric_limits<float>::quiet_NaN();
    CHECK_EQ(bright({sheet}, e), none);
    r.dev->wait_idle();
    w.own.shutdown();
    own::drop(r.dev->device(), sampler);
}

// A mark that writes depth, as the map's cursors and the bars over heads do, hides the light behind a weapon that is farther away. Particles are not hidden by it.
NXTEST(sheets_and_marks) {
    for (const float depth : {0.1f / 4, 0.1f / 6}) {   // 4 and 6 away, the light is 5 away
        Rig r;
        REQUIRE(r.make());
        bool marked = false;
        World w(r, std::make_unique<Mark>(marked, depth));
        REQUIRE(w.ok);
        const own::Effects e = even_sky();
        static VkImageView grey;
        static VkSampler sampler;
        VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        sampler = own::make_sampler(r.dev->device(), si);
        REQUIRE(sampler != VK_NULL_HANDLE);
        grey = r.paint([](uint32_t, uint32_t) { return Rgb{0.4f, 0.4f, 0.4f}; }, 8, 8).view;
        w.texture = [](uint64_t handle) { return handle == 7 ? own::Picture{grey, sampler, 1} : own::Picture{}; };
        own::LightSheet sheet;
        sheet.picture = 7;
        for (int i = 0; i < 5; ++i) {
            const float x = static_cast<float>(i) - 2;
            sheet.lines.push_back({{x, 0, -5}, {x, 4, -5}, static_cast<float>(i) / 4});
        }
        sheet.across[0] = 1;
        sheet.across[1] = 0;
        Effect spark(0, 2, -5, 4);
        spark.color(0, 0.5f, 0);
        const auto seen = [&](bool trail, const own::Effects& with_these) {
            w.sheets.clear();
            if (trail) w.sheets = {sheet};
            const std::vector<uint8_t> px = w.show(with_these, 10, 12);
            return px.empty() ? -1 : int{at(px, 64, 48)[1]};
        };
        CHECK(seen(true, e) > seen(false, e) + 20);
        marked = true;
        const int mark = seen(false, e), both = seen(true, e), all = seen(true, with(e, {spark}));
        CHECK(mark >= 0);
        if (depth > 0.1f / 5) CHECK_EQ(both, mark);
        else CHECK(both > mark + 20);
        CHECK(all > mark + 20);
        r.dev->wait_idle();
        w.own.shutdown();
        own::drop(r.dev->device(), sampler);
    }
}

NXTEST(particles_shaded_glow) {
    Rig r;
    REQUIRE(r.make());
    World w(r);
    REQUIRE(w.ok);
    own::Effects e = even_sky();
    e.tone.wide = false;
    static VkImageView left, up, three;
    static VkSampler sampler;
    VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sampler = own::make_sampler(r.dev->device(), si);
    REQUIRE(sampler != VK_NULL_HANDLE);
    left = r.paint([](uint32_t, uint32_t) { return Rgb{1, 0, 0}; }, 8, 8).view;           // normals that lean over to one side, and up
    up = r.paint([](uint32_t, uint32_t) { return Rgb{0, 1, 0}; }, 8, 8).view;
    three = r.paint([](uint32_t, uint32_t) { return Rgb{0.9f, 0.5f, 0.1f}; }, 8, 8).view;   // three grey pictures in one
    w.texture = [](uint64_t handle) {
        return handle == 7 ? own::Picture{left, sampler, 1} : handle == 8 ? own::Picture{up, sampler, 1} : handle == 9 ? own::Picture{three, sampler, 1} : own::Picture{};
    };
    own::Lens lens;
    const auto seen = [&](uint32_t flags, uint64_t normals, const std::function<void(Effect&)>& more = {}) {
        Effect f(0, 2, -5, 8);
        f.kind.look.flags = flags;
        f.kind.map[1] = normals;
        f.kind.look.pictures = normals ? 2 : 0;
        if (more) more(f);
        own::Effects all = with(e, {f});
        all.lens = lens;
        const std::vector<uint8_t> px = w.show(all, 10, 0.05f);
        const uint8_t* p = px.empty() ? nullptr : at(px, 80, 60);
        return p ? std::array<int, 3>{p[0], p[1], p[2]} : std::array<int, 3>{-1, -1, -1};
    };
    const auto grey = [](std::array<int, 3> c) { return c[1]; };
    const int plain = grey(seen(0, 0)), third = grey(seen(0, 0, [](Effect& f) { f.kind.look.color_scale = 0.3f; }));
    CHECK(plain > third + 40 && third > 10);
    // The lamp is at (0, 100, 100), so nearly as high as it is in front of the picture.
    const int front = grey(seen(Look::kLamp, 0)), about = grey(seen(0, 0, [](Effect& f) { f.kind.look.color_scale = 0.731f; }));
    CHECK(near(front, static_cast<float>(about), 2));
    CHECK(near(grey(seen(Look::kLamp | Look::kNormalMap, 7)), static_cast<float>(third), 2));    // to the side: as dark as it gets
    const int above = grey(seen(Look::kLamp | Look::kNormalMap, 8));
    CHECK(above > third + 20 && above < plain - 5);
    const int fixed = grey(seen(0, 0, [](Effect& f) { f.kind.look.color_scale = 0.70711f; }));
    CHECK(near(grey(seen(Look::kLamp | Look::kLampFixed | Look::kNormalMap, 8)), static_cast<float>(fixed), 2));
    // One colour from above, one from below, and between them half of each.
    const auto two = [](Effect& f) {
        std::copy_n(std::array<float, 3>{1, 0, 0}.data(), 3, f.kind.look.tint);
        std::copy_n(std::array<float, 3>{0, 0, 1}.data(), 3, f.kind.look.low);
    };
    const auto top = seen(Look::kLamp | Look::kLampFixed | Look::kNormalMap | Look::kTwoTone, 8, two), side = seen(Look::kTwoTone, 0, two);
    CHECK(top[0] > 100 && top[2] < 8);
    CHECK(side[0] > 50 && near(side[0], static_cast<float>(side[2]), 3) && side[1] < 8);
    // Darker where a ball that stands on its head would turn away from up and south: here a third of the way from the lower edge, which is bright, to the upper one.
    const int ball = grey(seen(0, 0, [](Effect& f) { f.kind.look.more = Look::kRound; })), as_dark = grey(seen(0, 0, [](Effect& f) { f.kind.look.color_scale = 0.675f; }));
    CHECK(near(ball, static_cast<float>(as_dark), 3));
    // The lens: sharp, half soft, wholly soft. The particle is 5 m away.
    const auto pick = [&](float size, float distance, uint32_t flags = 0) {
        lens.size = size;
        lens.distance = distance;
        return grey(seen(Look::kFocusPick, 0, [flags](Effect& f) {
            f.kind.map[0] = 9;
            f.kind.look.picture[0].flags = flags;
            f.kind.look.pictures = 1;
        }));
    };
    const auto of = [&](float scale) { return static_cast<float>(grey(seen(0, 0, [&](Effect& f) { f.kind.look.color_scale = scale; }))); };
    CHECK(near(pick(0, 6), of(0.9f), 2) && near(pick(1, 5), of(0.9f), 2));
    CHECK(near(pick(0.125f, 7.5f), of(0.5f), 2));       // half of the way
    CHECK(near(pick(1, 10), of(0.1f), 2) && near(pick(0.09375f, 7.5f), of(0.6f), 2));
    CHECK(near(pick(0.09375f, 7.5f, own::ParticlePicture::kSquare), of(0.36f), 2));   // of what is mixed
    // Another kind has a level for each, and grows: here from 12.8 pixels on each side to 14.7. The picture itself is blurred by the lens too, equally at
    // both distances, because only the sky behind it counts there.
    const auto wide = [&](float size, float distance, float x = 0, float large = 2) {
        Effect f(x, 2, -5, large);
        f.color(0, 0, 0);
        f.kind.look.more = Look::kLevelPick;
        own::Effects all = with(e, {f});
        all.lens.size = size;
        all.lens.distance = distance;
        const std::vector<uint8_t> px = w.show(all, 10, 0.05f);
        return px.empty() ? -1 : int{at(px, x > 0 ? 127 : 77, 48)[1]};
    };
    CHECK(wide(0, 10) > 100);
    CHECK(wide(1, 10) < wide(1, 5) - 20);
    CHECK(wide(1, 10, 5.05f, 0.05f) < wide(1, 5, 5.05f, 0.05f) - 8);   // from outside of the picture into it
    r.dev->wait_idle();
    w.own.shutdown();
    own::drop(r.dev->device(), sampler);
}

// Pictures that flow. The first texture is dark on its left half and bright on its right one, and the pixel looked at lies at 0.66 of it.
NXTEST(particles_flow) {
    Rig r;
    REQUIRE(r.make());
    World w(r);
    REQUIRE(w.ok);
    own::Effects e = even_sky();
    e.tone.wide = false;
    static VkImageView halves, left, right;
    static VkSampler sampler;
    VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sampler = own::make_sampler(r.dev->device(), si);
    REQUIRE(sampler != VK_NULL_HANDLE);
    halves = r.paint([](uint32_t x, uint32_t) { const float v = x < 4 ? 0.2f : 0.8f; return Rgb{v, v, v}; }, 8, 8).view;
    left = r.paint([](uint32_t, uint32_t) { return Rgb{0, 0.5f, 0}; }, 8, 8).view;
    right = r.paint([](uint32_t, uint32_t) { return Rgb{1, 0, 0}; }, 8, 8).view;
    w.texture = [](uint64_t handle) {
        return handle == 7 ? own::Picture{halves, sampler, 1} : handle == 8 ? own::Picture{left, sampler, 1} : handle == 9 ? own::Picture{right, sampler, 1} : own::Picture{};
    };
    const auto seen = [&](const std::function<void(Effect&)>& more) {
        Effect f(0, 2, -5, 8);
        more(f);
        const std::vector<uint8_t> px = w.show(with(e, {f}), 10, 0.05f);
        return px.empty() ? -1 : int(at(px, 80, 60)[1]);
    };
    const auto of = [&](float scale) { return static_cast<float>(seen([&](Effect& f) { f.kind.look.color_scale = scale; })); };
    const float dark = of(0.2f), bright = of(0.8f), between = of(0.5f);
    CHECK(dark > 10 && between > dark + 20 && bright > between + 20);
    // Without an end: by a whole width in a second.
    const auto endless = [&](float time, float way) {
        w.time = time;
        const int v = seen([&](Effect& f) {
            f.kind.map[0] = 7;
            f.kind.map[2] = 8;
            f.kind.look.pictures = 5;
            f.kind.look.more = Look::kFlow;
            f.kind.look.flow_speed = 100;
            f.kind.look.flow = way;
        });
        w.time = 0;
        return v;
    };
    CHECK(near(endless(0.25f, 0), bright, 2) && near(endless(0, 0.5f), bright, 2));
    CHECK(near(endless(0, 1), dark, 2) && near(endless(0.5f, 1), dark, 2));      // each copy alone, half of the way along
    CHECK(near(endless(0.25f, 1), between, 2));                                  // both, by a quarter and by three
    CHECK(near(endless(0.125f, 1), of(0.35f), 2));                               // by 0.625, which has three quarters of it, and by 0.125
    // From the first cell to the second, a quarter of the way there.
    const auto cells = [&](float life, float way) {
        return seen([&](Effect& f) {
            f.kind.map[0] = 7;
            f.kind.map[2] = 9;
            f.kind.look.pictures = 5;
            f.kind.look.more = Look::kPatternFlow;
            f.kind.look.flow = way;
            own::ParticlePicture& p = f.kind.look.picture[0];
            p.flags = own::ParticlePicture::kFit;
            p.patterns = 2;
            p.order[1] = 1;
            p.cells[0] = 2;
            f.list[0].life = life;
        });
    };
    CHECK(near(cells(10, 0), bright, 2) && near(cells(20, 0), between, 2) && near(cells(40, 0), of(0.35f), 2));
    CHECK(near(cells(40, 2), of(0.65f), 2));                                     // the one moved by half a width, the other by one and a half
    // A flow that lacks one of its two pictures is left out: the shader reads both without asking. Its neighbour is drawn all the same.
    const int nothing = seen([](Effect& f) { f.list.clear(); });
    for (const uint32_t flow : {uint32_t{Look::kFlow}, uint32_t{Look::kPatternFlow}})
        for (const uint32_t pictures : {0u, 1u, 3u, 4u, 5u}) {
            const auto show = [&](bool first) {
                Effect f(0, 2, -5, 8), plain(0, 2, -4, 8);
                f.kind.map[0] = 7;
                f.kind.map[1] = f.kind.map[2] = 8;
                f.kind.look.pictures = pictures;
                f.kind.look.more = flow;
                plain.kind.look.color_scale = 0.5f;
                const std::vector<uint8_t> px = w.show(first ? with(e, {f}) : with(e, {f, plain}), 10, 0.05f);
                return px.empty() ? -1 : int(at(px, 80, 60)[1]);
            };
            CHECK((show(true) == nothing) == (pictures != 5));
            CHECK(near(show(false), between, 2));
        }
    r.dev->wait_idle();
    w.own.shutdown();
    own::drop(r.dev->device(), sampler);
}

// Those on the picture: a place of theirs is 540 from the middle to the upper edge and at 16:9 960 to the right one, wherever the camera is.
NXTEST(particles_on_screen) {
    Rig r;
    REQUIRE(r.make());
    World w(r);
    REQUIRE(w.ok);
    const own::Effects e = even_sky();
    const auto dark = [&](const std::vector<uint8_t>& px, uint32_t x, uint32_t y) { return at(px, x, y)[1] < 10; };
    const auto show = [&](const std::function<void(Effect&)>& more = {}) {
        Effect f(480, 270, 40, 240);                                             // 16 pixels wide and 21.3 high, around (96, 24)
        f.color(0, 0, 0);
        f.emitter.on_screen = true;
        f.kind.look.test = own::ParticleTest::Always;
        if (more) more(f);
        return w.show(with(e, {f}), 0.3f, 1);                                    // a wall before the camera
    };
    const auto placed = [&](const std::vector<uint8_t>& px) {
        return !px.empty() && dark(px, 96, 24) && dark(px, 89, 24) && dark(px, 102, 24) && dark(px, 96, 15) && dark(px, 96, 33) && !dark(px, 86, 24) && !dark(px, 106, 24) &&
               !dark(px, 96, 11) && !dark(px, 96, 37);
    };
    const float normal[16] = {0.5625f, 0, 0, 0, 0, 1, 0, -2, 0, 0, 0, 0.1f, 0, 0, -1, 0};   // 16:9, on a picture whose pixels are not square
    const float other[16] = {0, 0, 0.5625f, 3.9375f, 0, 1, 0, -4, 0, 0, 0, 0.1f, 1, 0, 0, 9};   // somewhere else, and looking along x
    const float wide[16] = {0.421875f, 0, 0, 0, 0, 1, 0, -2, 0, 0, 0, 0.1f, 0, 0, -1, 0};    // 4/3 as wide: around (88, 24), 12 wide
    w.camera = wide;
    const std::vector<uint8_t> px = show();
    CHECK(!px.empty() && dark(px, 88, 24) && dark(px, 83, 24) && dark(px, 92, 24) && !dark(px, 80, 24) && !dark(px, 95, 24) && dark(px, 88, 15) && !dark(px, 88, 11));
    w.camera = other;
    CHECK(placed(show()));
    w.camera = normal;
    CHECK(placed(show()));
    CHECK(placed(show([](Effect& f) {                                            // moved by its emitter
        f.list[0].place[0] = 0;
        f.emitter.axes[3] = 480;
    })));
    CHECK(placed(show([](Effect& f) { f.kind.look.facing = own::ParticleFacing::PlaneXY; })));
    // Some have a depth of their own. The farthest of all is seen where nothing is before it.
    const auto deep = [&](float depth, float wall, float half) {
        Effect f(480, 270, 40, 240);
        f.color(0, 0, 0);
        f.emitter.on_screen = true;
        f.kind.look.more = Look::kOwnDepth;
        f.kind.look.depth = depth;
        return w.show(with(e, {f}), wall, half);
    };
    CHECK(placed(deep(1, 0.3f, 1)));
    CHECK(placed(deep(0.5f, 0.3f, 1)));                   // the wall's depth is a third
    const std::vector<uint8_t> hidden = deep(0.3f, 0.3f, 1), last = deep(0, 100, 300);
    CHECK(!hidden.empty() && !dark(hidden, 96, 24) && !last.empty() && !dark(last, 96, 24));
    CHECK(placed(deep(0, 100, 0.01f)));                // beside a wall is nothing
    // The others have that of a flat view, which begins at 100 and is 300 deep. What lies outside of it is not drawn, whatever the test says.
    for (const auto& [z, seen] : {std::pair{99.0f, true}, {101.0f, false}, {-199.0f, true}, {-201.0f, false}, {600.0f, false}, {-600.0f, false}}) {
        const auto at_z = [&, z = z](int way) {
            return show([&](Effect& f) {
                f.list[0].place[2] = way ? 0 : z;
                if (way) f.emitter.axes[11] = z;           // moved by its emitter
            });
        };
        for (const int way : {0, 1}) {
            const std::vector<uint8_t> shown = at_z(way);
            CHECK(seen ? placed(shown) : !shown.empty() && !dark(shown, 96, 24));
        }
        own::Effects apart = with(e, {[] {                 // by axes of its own
            Effect f(0, 0, 0, 240);
            f.color(0, 0, 0);
            f.emitter.on_screen = true;
            f.kind.look.test = own::ParticleTest::Always;
            f.list[0].axes = 0;
            return f;
        }()});
        auto p = std::make_shared<own::Particles>(*apart.particles);
        p->axes.push_back({1, 0, 0, 480, 0, 1, 0, 270, 0, 0, 1, z});
        apart.particles = p;
        const std::vector<uint8_t> own_way = w.show(apart, 0.3f, 1);
        CHECK(seen ? placed(own_way) : !own_way.empty() && !dark(own_way, 96, 24));
        Effect f(480, 270, z, 240);                        // but not those with a depth of their own
        f.color(0, 0, 0);
        f.emitter.on_screen = true;
        f.kind.look.more = Look::kOwnDepth;
        f.kind.look.depth = 1;
        CHECK(placed(w.show(with(e, {f}), 0.3f, 1)));
    }
    // Behind a wall whose depth is a third is what has less.
    for (const auto& [z, seen] : {std::pair{-20.0f, true}, {20.0f, false}}) {
        const std::vector<uint8_t> shown = show([&, z = z](Effect& f) {
            f.list[0].place[2] = z;
            f.kind.look.test = own::ParticleTest::NearerOrSame;
        });
        CHECK(seen ? placed(shown) : !shown.empty() && !dark(shown, 96, 24));
    }
    // One that is turned is as wide on both sides, for that view has no perspective, and is cut where it leaves it: at each end the other half is left.
    const auto turned = [&](float z, bool by_emitter) {    // 8 pixels wide, and 104 to both sides in depth
        return show([&](Effect& f) {
            f.list[0].place[2] = z;
            f.kind.look.turn = own::ParticleTurn::Yzx;
            f.list[0].turn[1] = 1.0471976f;
            if (!by_emitter) return;
            f.kind.look.turn = own::ParticleTurn::None;
            f.kind.look.facing = own::ParticleFacing::PlaneXY;
            for (float& v : f.list[0].place) v = 0;
            f.emitter.axes = {0.5f, 0, 0.8660254f, 480, 0, 1, 0, 270, -0.8660254f, 0, 0.5f, z};
        });
    };
    for (const bool by_emitter : {false, true}) {
        const std::vector<uint8_t> middle = turned(-50, by_emitter), begins = turned(100, by_emitter), ends = turned(-200, by_emitter);
        CHECK(!middle.empty() && dark(middle, 93, 24) && dark(middle, 98, 24) && !dark(middle, 90, 24) && !dark(middle, 101, 24));
        CHECK(!begins.empty() && !ends.empty() && dark(begins, 93, 24) != dark(begins, 98, 24) && dark(ends, 93, 24) != dark(ends, 98, 24) && dark(begins, 93, 24) != dark(ends, 93, 24));
    }
    // The same for one that lies along its way, which leads up and to the eye: 10.7 pixels high.
    const auto along = [&](float z) {
        return show([&](Effect& f) {
            f.list[0].place[2] = z;
            f.kind.moves = false;
            f.kind.look.facing = own::ParticleFacing::Velocity;
            f.list[0].velocity[1] = 50;
            f.list[0].velocity[2] = 86.60254f;
        });
    };
    const std::vector<uint8_t> middle = along(-50), begins = along(100), ends = along(-200);
    CHECK(!middle.empty() && dark(middle, 96, 21) && dark(middle, 96, 27) && !dark(middle, 96, 16) && !dark(middle, 96, 31));
    CHECK(!begins.empty() && !ends.empty() && !dark(begins, 96, 21) && dark(begins, 96, 27) && dark(ends, 96, 21) && !dark(ends, 96, 27));

    // The eye of that view stands before the picture's middle. What turns to it is seen whole there, and from the side near the edges: 4.8 pixels wide of 16,
    // and 10.3 high of 21.3 above the middle.
    const float rolled[16] = {0.45f, 0.3375f, 0, -0.675f, -0.6f, 0.8f, 0, -1.6f, 0, 0, 0, 0.1f, 0, 0, -1, 0};
    for (const float* const camera : {normal, other, rolled}) {
        w.camera = camera;
        const auto turns_to_it = [&](float x, float y, own::ParticleFacing facing) {
            return show([&](Effect& f) {
                f.list[0].place[0] = x;
                f.list[0].place[1] = y;
                f.list[0].place[2] = -50;
                f.kind.look.facing = facing;
            });
        };
        using F = own::ParticleFacing;
        const std::vector<uint8_t> whole = turns_to_it(0, 0, F::Camera), above = turns_to_it(0, 270, F::Camera), flat = turns_to_it(480, 0, F::Screen);
        CHECK(!whole.empty() && dark(whole, 57, 48) && dark(whole, 70, 48) && dark(whole, 64, 39) && dark(whole, 64, 57));
        CHECK(!above.empty() && dark(above, 64, 24) && dark(above, 57, 24) && dark(above, 70, 24) && dark(above, 64, 20) && dark(above, 64, 27) && !dark(above, 64, 16) && !dark(above, 64, 31));
        CHECK(!flat.empty() && dark(flat, 89, 48) && dark(flat, 102, 48));
        for (const auto& [x, at_x] : {std::pair{480.0f, 96u}, {-480.0f, 32u}}) {
            const std::vector<uint8_t> beside = turns_to_it(x, 0, F::Camera);
            CHECK(!beside.empty() && dark(beside, at_x, 48) && dark(beside, at_x, 39) && dark(beside, at_x, 57) && !dark(beside, at_x - 5, 48) && !dark(beside, at_x + 4, 48));
        }
        // And one that fades where it is seen from the side does it towards the edges.
        const auto fades = [&](float x, uint32_t at_x) {
            const std::vector<uint8_t> px = show([&](Effect& f) {
                f.list[0].place[0] = x;
                f.list[0].place[1] = 0;
                f.list[0].place[2] = -50;
                f.kind.look.flags |= Look::kCornerAngleFade;
                f.kind.look.angle_fade[0] = 0.2f;
                f.kind.look.angle_fade[1] = 1;
            });
            return px.empty() ? -1 : int(at(px, at_x, 48)[1]);
        };
        const int wall = at(whole, 20, 48)[1], middle_fades = fades(0, 64), edge_fades = fades(720, 112);
        CHECK(middle_fades >= 0 && middle_fades < wall - 40 && edge_fades > wall - 15);
    }
}

// By day the exposure is so small that what shines is more than a picture can hold. It keeps its hue then.
NXTEST(particles_brighter_than_a_picture_holds) {
    Rig r;
    REQUIRE(r.make());
    World w(r);
    REQUIRE(w.ok);
    own::Effects e = even_sky();
    e.exposure.fixed = 0.0003f;                            // 65000 is shown as 19.5
    e.tone.wide = false;                                   // the channels are what is given here
    const auto show = [&](float red, float green, uint32_t more, float alpha) {
        Effect f(0, 2, -5, 4);
        f.color(red, green, 0, alpha);
        f.kind.look.more = more;
        const std::vector<uint8_t> px = w.show(with(e, {f}), 0, 0.05f);
        return px.empty() ? std::array<int, 2>{-1, -1} : std::array<int, 2>{at(px, 80, 60)[0], at(px, 80, 60)[1]};
    };
    for (const uint32_t more : {0u, uint32_t{Look::kTakesLight}}) {
        const auto dim = show(19, 0.19f, more, 1);
        CHECK(dim[0] == 255 && dim[1] > 80 && dim[1] < 160);
        for (const auto& [red, alpha] : {std::pair{190.0f, 1.0f}, {1900.0f, 1.0f}, {1e9f, 1.0f}, {380.0f, 0.999f}}) {
            const auto shown = show(red, red / 100, more, alpha);
            CHECK(shown[0] == 255);
            CHECK(near(shown[1], dim[1], 3));
        }
    }
    r.dev->wait_idle();
    w.own.shutdown();
}

// Those that only shine by themselves have a shorter shader. It shows them as the long one does, which draws them as soon as they have two tones, here twice the
// same one.
NXTEST(particles_plain) {
    Rig r;
    REQUIRE(r.make());
    World w(r);
    REQUIRE(w.ok);
    const own::Effects e = even_sky();
    static VkImageView spots, ways;
    static VkSampler sampler;
    VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sampler = own::make_sampler(r.dev->device(), si);
    REQUIRE(sampler != VK_NULL_HANDLE);
    spots = r.paint([](uint32_t x, uint32_t y) { return Rgb{x / 63.0f, y / 63.0f, (x ^ y) / 63.0f}; }, 64, 64).view;
    ways = r.paint([](uint32_t x, uint32_t y) { return Rgb{0.5f + 0.4f * std::sin(x * 0.2f), 0.7f, 0.5f + 0.4f * std::cos(y * 0.3f)}; }, 64, 64).view;
    w.texture = [](uint64_t handle) { return handle == 7 ? own::Picture{spots, sampler, 1} : handle == 8 ? own::Picture{ways, sampler, 1} : own::Picture{}; };
    const std::vector<uint8_t> none = w.show(e, 10, 0.05f);
    REQUIRE(!none.empty());
    using In = own::ParticleInput;
    const std::pair<const char*, std::function<void(Effect&)>> kinds[] = {
        {"its own colour", [](Effect& f) { f.kind.look.pictures = 0; }},
        {"one picture", [](Effect&) {}},
        {"three pictures", [](Effect& f) { f.kind.look.pictures = 7; f.kind.look.color_mix[1] = own::ParticleMix::Add; }},
        {"moved", [](Effect& f) { f.kind.look.pictures = 3; f.kind.look.flags = Look::kDistort; f.kind.look.distort[0] = f.kind.look.distort[1] = 0.3f; }},
        {"moved, alone", [](Effect& f) { f.kind.look.flags = Look::kDistort; }},
        {"inputs", [](Effect& f) { f.kind.look.pictures = 3; f.kind.look.alpha_input[0] = In::Other; f.kind.look.color_input[1] = In::Inverse; }},
        {"two colours", [](Effect& f) { f.kind.look.color_from = own::ParticleColor::Between; f.emitter.color[1][0] = 0.1f; f.kind.look.more = Look::kSecondColor; }},
        {"eaten away", [](Effect& f) { f.kind.look.alpha_input[0] = In::Other; f.kind.look.alpha_from = own::ParticleAlpha::Sum; }},
        {"soft", [](Effect& f) { f.kind.look.flags = Look::kSoft | Look::kEffectColor; f.kind.look.soft = 8; }},
        {"by its angle", [](Effect& f) { f.kind.look.flags = Look::kAngleFade; f.kind.look.angle_fade[0] = 0.5f; }},
        {"round", [](Effect& f) { f.kind.look.more = Look::kRound; }},
        {"scene's colours", [](Effect& f) { f.kind.look.flags = Look::kSceneColors; }},
        {"cut out", [](Effect& f) { f.kind.look.alpha_input[0] = In::Other; f.kind.look.flags = Look::kSolid; f.kind.look.alpha_test = 4; f.kind.look.alpha_limit = 0.5f; }},
    };
    for (const auto& [name, change] : kinds)
        for (const own::ParticleBlend blend : {own::ParticleBlend::Over, own::ParticleBlend::Add, own::ParticleBlend::Subtract, own::ParticleBlend::Screen, own::ParticleBlend::Multiply}) {
            Effect f = Effect(0, 2, -5, 4).color(0.9f, 0.5f, 0.3f, 0.7f).blend(blend);
            f.kind.map[0] = f.kind.map[2] = 7;
            f.kind.map[1] = 8;
            f.kind.look.pictures = 1;
            change(f);
            const std::vector<uint8_t> is = w.show(with(e, {f}), 10, 0.05f);
            const bool lies = blend != own::ParticleBlend::Subtract && blend != own::ParticleBlend::Multiply;
            CHECK_EQ(w.own.stats().plain_draws, lies ? 1u : 0u);
            f.kind.look.flags |= Look::kTwoTone;
            const std::vector<uint8_t> as = w.show(with(e, {f}), 10, 0.05f);
            CHECK_EQ(w.own.stats().plain_draws, 0u);
            REQUIRE(!is.empty() && is.size() == as.size());
            size_t other = 0, there = 0;
            for (size_t i = 0; i < is.size(); ++i) {
                other += !near(is[i], as[i], 1);
                there += !near(is[i], none[i], 1);
            }
            if (other || there < 100) std::printf("    %s, blend %u: %zu are others, %zu there\n", name, static_cast<uint32_t>(blend), other, there);
            CHECK(other == 0 && there >= 100);
        }
    // One of each kind over the other, in both orders.
    for (const bool first : {true, false}) {
        Effect plain = Effect(0, 2, -5, 4).color(0.9f, 0.5f, 0.3f, 0.7f), tinted = Effect(0.5f, 2, -5, 4).color(0.3f, 0.5f, 0.9f, 0.7f);
        tinted.kind.look.flags = Look::kTwoTone;
        std::fill_n(tinted.kind.look.low, 3, 0.2f);
        std::fill_n(tinted.kind.look.tint, 3, 0.2f);
        const auto both = [&] { return w.show(first ? with(e, {plain, tinted}) : with(e, {tinted, plain}), 10, 0.05f); };
        const std::vector<uint8_t> is = both();
        plain.kind.look.flags |= Look::kTwoTone;
        const std::vector<uint8_t> as = both();
        REQUIRE(!is.empty() && is.size() == as.size());
        size_t other = 0;
        for (size_t i = 0; i < is.size(); ++i) other += !near(is[i], as[i], 1);
        if (other) std::printf("    both, the short one %s: %zu are others\n", first ? "first" : "last", other);
        CHECK(other == 0);
    }
    own::drop(r.dev->device(), sampler);
}

// Light in the lens goes by as much as something covers the sun. Its square is 1 pixel wide here, the moon's 6.
NXTEST(particles_flare) {
    Rig r;
    REQUIRE(r.make());
    World w(r);
    REQUIRE(w.ok);
    own::Effects e = even_sky();
    e.tone.wide = false;
    const auto seen = [&](uint32_t kind, float x, float sun_size = 0.001f, float alpha = 1, bool split = false) {   // towards x pixels right of the middle
        own::Effects to = e;
        const float aside = x * 10 / 64, length = std::hypot(aside, 10.0f);
        float* const way = kind & Look::kMoonFlare ? to.sky.moon.direction : to.sky.sun_direction;
        way[0] = aside / length;
        way[1] = 0;
        way[2] = -10 / length;
        to.sky.sun_size = sun_size;
        Effect f(-3, 2, -5, 1);
        f.color(1, 0, 0, alpha);
        f.kind.look.more = kind;
        const std::vector<uint8_t> px = w.show(with(to, {f}), 10, 1, true, split);   // the wall reaches 6.4 pixels to each side
        return px.empty() ? -1 : int(at(px, 26, 48)[0]);
    };
    const int none = seen(0, 0, 0.001f, 0), all = seen(0, 0);
    CHECK(all > none + 40);
    CHECK(near(seen(Look::kSunFlare, 0), static_cast<float>(none), 2) && near(seen(Look::kSunFlare, 12), static_cast<float>(all), 2));
    CHECK(near(seen(Look::kSunFlare, 12, 0), static_cast<float>(none), 2));      // there is no sun
    CHECK(near(seen(Look::kMoonFlare, 0), static_cast<float>(none), 2) && near(seen(Look::kMoonFlare, 12), static_cast<float>(all), 2));
    const int half = seen(Look::kMoonFlare, 6.4f);
    CHECK(half > seen(0, 0, 0.001f, 0.4f) && half < seen(0, 0, 0.001f, 0.7f));
    // It turns in the picture as its emitter does: the game points some along the line through the sun and the middle. Use a turn of 0.7 radians for the two axes.
    own::Effects open = e;
    open.sky.sun_direction[0] = 0;
    open.sky.sun_direction[1] = 0.6f;
    open.sky.sun_direction[2] = -0.8f;
    open.sky.sun_size = 0.001f;
    const auto turned = [&](uint32_t more, own::ParticleFacing facing, float by) {
        Effect f(0, 0, 0, 1);
        f.color(1, 0, 0);
        f.list[0].size[1] = 0.4f;                      // twice as wide as it is high, and beside its place
        f.list[0].size[0] = 0.8f;
        f.kind.look.centre[0] = -0.6f;
        f.kind.look.more = more;
        f.kind.look.facing = facing;
        const float x = std::cos(0.7f) * by, y = std::sin(0.7f) * by;
        f.emitter.axes = {x, -y, 0, -2, y, x, 0, 2, 0, 0, by, -5};
        return w.show(with(open, {f}), 10, 0.05f);
    };
    const std::vector<uint8_t> is = turned(Look::kSunFlare, own::ParticleFacing::Screen, 2), as = turned(0, own::ParticleFacing::PlaneXY, 1), straight = turned(0, own::ParticleFacing::Screen, 1);
    REQUIRE(!is.empty() && !as.empty() && !straight.empty());
    size_t other = 0, moved = 0;
    for (size_t i = 0; i < is.size(); ++i) {
        other += !near(is[i], as[i], 2);
        moved += !near(straight[i], as[i], 20);
    }
    CHECK(other <= 8 && moved > 40);                   // points at an edge
    // In the split view only the left half is ours, and everything stays where it is.
    CHECK(near(seen(Look::kSunFlare, 0, 0.001f, 1, true), static_cast<float>(none), 2) && near(seen(Look::kSunFlare, -12, 0.001f, 1, true), static_cast<float>(all), 2));
    CHECK(near(seen(Look::kMoonFlare, -6.4f, 0.001f, 1, true), static_cast<float>(half), 12));
}

// Seen from outside, an emitter's particles show on the side that is towards the camera only. The camera is 5 m from this one's middle.
NXTEST(particles_near_side) {
    Rig r;
    REQUIRE(r.make());
    World w(r);
    REQUIRE(w.ok);
    own::Effects e = even_sky();
    e.tone.wide = false;
    const auto seen = [&](uint32_t flags, float x, float z, float from = 1) {
        Effect f(x, 0, z, 2);
        f.color(1, 0, 0);
        f.kind.look.flags = flags;
        f.kind.look.near_from = from;
        f.emitter.axes[7] = 2;
        f.emitter.axes[11] = -5;
        const std::vector<uint8_t> px = w.show(with(e, {f}), 10, 0.05f);
        const uint8_t* p = px.empty() ? nullptr : at(px, static_cast<uint32_t>(64 + 64 * x / (5 - z)), 48);
        return p ? p[0] - p[1] : -1000;                // how red it is. What is behind it is grey
    };
    const int full = seen(0, 0, -1), front = seen(0, 0, 1);
    REQUIRE(full > 100 && front > 100);
    CHECK_EQ(seen(Look::kNearSide, 0, 1), front);
    CHECK_EQ(std::abs(seen(Look::kNearSide, 0, -1)), 0);
    const int side = seen(Look::kNearSide, 0.7071f, 0.7071f), whole = seen(0, 0.7071f, 0.7071f);   // 45 degrees off the way to the camera: half of it
    CHECK(side < whole - 20 && side > 20);
    CHECK_EQ(std::abs(seen(Look::kNearSide, 0.7071f, -0.7071f)), 0);
    // Where it is all gone from 200 m on, the other side is nearly all there.
    const int far_side = seen(Look::kNearSide, 0, -1, 200);
    CHECK(far_side > full - 12 && far_side < full);
    // In the emitter's middle it has no side: it goes with the distance alone.
    const int middle = seen(0, 0, 0), half = seen(Look::kNearSide, 0, 0, 10);
    CHECK_EQ(std::abs(seen(Look::kNearSide, 0, 0)), 0);
    CHECK(half > 20 && half < middle - 20 && seen(Look::kNearSide, 0, 0, 50) > half + 20);
    // As in the game, measure the angle at the emitter after the move toward the eye.
    using Triple = std::array<float, 3>;
    const struct { Triple place, eye; float from, seam, offset; } cases[] = {
        {{1, 2, 1}, {1, 2, 13}, 1, 180, 0}, {{3, 2, 3}, {1, 2, 13}, 1, 180, 0}, {{3, 2, 1}, {1, 2, 13}, 10, 90, 0},
        {{3, 2, 3}, {1, 2, 13}, 10, 90, 0}, {{3, 2, 3}, {1, 2, 7}, 10, 90, 0}, {{3, 2, 1}, {1, 2, 7}, 10, 90, 0},
        {{3, 2, 1}, {1, 2, 8}, 15, 180, 0}, {{2, 4, 3.5f}, {1, 2, 13}, 5, 20, 0}, {{3, 2, 4}, {1, 2, 13}, 5, 20, 0},
        {{3, 1, 3.5f}, {6, 9, 13}, 20, 20, 4}, {{3, 1, 3.5f}, {6, 9, 13}, 20, 20, 0},
    };
    for (const auto& c : cases) {
        // A camera at that place, turned to the emitter at (1, 2, 3), and something large there, so that it is in the middle of the picture.
        Triple back = {c.eye[0] - 1, c.eye[1] - 2, c.eye[2] - 3};
        const float size = std::hypot(back[0], back[1], back[2]), level = std::hypot(back[0], back[2]) / size;
        for (float& v : back) v /= size;
        const Triple right = {back[2] / level, 0, -back[0] / level}, up = {back[1] * right[2] - back[2] * right[1], back[2] * right[0] - back[0] * right[2], back[0] * right[1] - back[1] * right[0]};
        const auto from_eye = [&](const Triple& v) { return -(v[0] * c.eye[0] + v[1] * c.eye[1] + v[2] * c.eye[2]); };
        const float m[16] = {right[0], right[1], right[2], from_eye(right), up[0], up[1], up[2], from_eye(up), 0, 0, 0, 0.1f, -back[0], -back[1], -back[2], -from_eye(back)};
        w.camera = m;
        const auto show = [&](bool side, float alpha) {
            Effect f(c.place[0], c.place[1], c.place[2], 20);
            f.color(0.4f, 0, 0, alpha);
            f.emitter.axes = {1, 0, 0, 1, 0, 1, 0, 2, 0, 0, 1, 3};
            for (int i = 0; i < 3; ++i) f.list[0].place[i] -= f.emitter.axes[4 * i + 3];
            f.kind.look.flags = (side ? Look::kNearSide : 0) | Look::kTowardsCamera;
            f.kind.look.offset = c.offset;
            f.kind.look.near_from = c.from;
            f.kind.look.near_side = c.seam;
            const std::vector<uint8_t> px = w.show(with(e, {f}), 100, 0.05f);
            return px.empty() ? std::array{-1, -1, -1} : std::array{int{at(px, 64, 48)[0]}, int{at(px, 64, 48)[1]}, int{at(px, 64, 48)[2]}};
        };
        using namespace particle_test;
        const Triple moved = add(c.place, times(unit(sub(c.eye, c.place)), c.offset));
        const float cosine = dot(back, unit(sub(moved, {1, 2, 3})));
        const float degrees = std::acos(std::clamp(cosine, -1.0f, 1.0f)) * 180 / std::acos(-1.0f);
        const float visible = smooth((90 + c.seam / 4 - degrees) / (90 - c.seam / 4));
        const float left = 1 - std::min(1.0f, size / c.from) * (1 - visible);
        const auto is = show(true, 1), as = show(false, left);
        for (int i = 0; i < 3; ++i) CHECK(is[i] >= 0 && std::abs(is[i] - as[i]) <= 1);
    }
    w.camera = nullptr;
}

// Effects that hang on something in the camera's way go with it.
NXTEST(particles_in_the_cameras_way) {
    Rig r;
    REQUIRE(r.make());
    World w(r);
    REQUIRE(w.ok);
    own::Effects e = even_sky();
    e.tone.wide = false;
    const auto seen = [&](float distance, float near_share, float alpha, uint32_t x) {
        Effect f(0, 2, -distance, 40);
        f.color(1, 0, 0, alpha);
        f.emitter.fades_near = near_share;
        const std::vector<uint8_t> px = w.show(with(e, {f}), 10, 0.05f);
        return px.empty() ? -1000 : at(px, x, 30)[0] - at(px, x, 30)[1];
    };
    const int full = seen(5, 0, 1, 64), some = seen(5, 0, 0.3f, 64);
    REQUIRE(full > 100 && some > 20 && some < full - 40);
    CHECK_EQ(seen(5, 1, 1, 64), full);                 // the place says no distances
    w.near_fade[0] = 6;
    w.near_fade[1] = 2;
    const auto left = [](float distance, uint32_t x) { // at a point of the row that is looked at
        const float across = (static_cast<float>(x) + 0.5f) / kW * 2 - 1, up = 30.5f / kH * 2 - 1, half = 1 - 0.5f * across * across;
        const float n = std::clamp((distance * std::sqrt(1 + across * across + up * up) - 2 * half) / (4 * half), 0.0f, 1.0f);
        return n * n * n * n;
    };
    for (const uint32_t x : {64u, 96u, 20u})
        for (const float distance : {4.0f, 5.0f}) {
            const float whole = left(distance, x);
            CHECK(std::abs(seen(distance, 1, 1, x) - seen(distance, 0, whole, x)) <= 2);
            CHECK(std::abs(seen(distance, 0.5f, 1, x) - seen(distance, 0, 0.5f + 0.5f * whole, x)) <= 2);
        }
    CHECK(left(4, 64) < 0.2f && left(4, 96) > left(4, 64) + 0.1f);
    CHECK_EQ(seen(8, 1, 1, 64), seen(8, 0, 1, 64));
    CHECK_EQ(seen(1.5f, 1, 1, 64), seen(1.5f, 0, 0, 64));
}

// Of a square that is cut to its picture nothing changes but what is gone, also where the picture is turned.
NXTEST(squares_cut_to_their_picture) {
    Rig r;
    REQUIRE(r.make());
    World w(r);
    REQUIRE(w.ok);
    const own::Effects e = even_sky();
    static VkImageView cells;
    static VkSampler sampler;
    VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.magFilter = si.minFilter = VK_FILTER_LINEAR;     // no steps, here or in the picture: at one the last digit of a place would decide what a pixel gets
    si.addressModeU = si.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sampler = own::make_sampler(r.dev->device(), si);
    REQUIRE(sampler != VK_NULL_HANDLE);
    cells = r.paint([](uint32_t x, uint32_t y) { return Rgb{0.1f + 0.9f * x / 63, 0.1f + 0.9f * y / 63, 0.5f}; }, 64, 64).view;
    w.texture = [](uint64_t handle) { return handle == 7 ? own::Picture{cells, sampler, 1} : own::Picture{}; };
    const std::vector<uint8_t> empty = w.show(e, 10, 0.05f);
    REQUIRE(!empty.empty());
    for (const float turn : {0.0f, 2.304f})
        for (const float spin : {0.0f, 3.14159265f / 2}) {      // of the particle: the cut goes with it
            Effect f(0, 2, -5, 4);
            f.kind.map[0] = 7;
            f.kind.look.pictures = 1;
            f.kind.look.picture[0].flags = own::ParticlePicture::kOnShape;
            f.kind.look.picture[0].turn = turn;
            f.kind.look.turn = own::ParticleTurn::Z;
            f.list[0].turn[2] = spin;
            const std::vector<uint8_t> whole = w.show(with(e, {f}), 10, 0.05f);
            for (const auto& [i, v] : {std::pair{0, -0.5f}, {1, -0.5f}, {2, 0.25f}, {3, 0.1f}}) f.kind.look.cut[i] = v;
            const std::vector<uint8_t> cut = w.show(with(e, {f}), 10, 0.05f);
            REQUIRE(!whole.empty() && !cut.empty());
            int inside = 0, outside = 0, wrong = 0, shown = 0;
            for (uint32_t y = 30; y < 66; ++y)
                for (uint32_t x = 40; x < 88; ++x) {
                    float a = (x + 0.5f - 64) / 51.2f, b = (47.5f - y) / 38.4f;    // from the middle of the square, 1: its size
                    if (spin > 0) b = -std::exchange(a, b);
                    const float room = std::min(0.25f - a, 0.1f - b);
                    if (std::abs(room) < 0.05f) continue;
                    const uint8_t *seen = at(cut, x, y), *all = at(whole, x, y), *none = at(empty, x, y);
                    ++(room > 0 ? inside : outside);
                    shown += !std::equal(all, all + 3, none);
                    for (int k = 0; k < 3; ++k) wrong += std::abs(seen[k] - (room > 0 ? all : none)[k]) > 1;
                }
            CHECK(inside > 300 && outside > 300 && shown > 1000);
            CHECK_EQ(wrong, 0);
        }
    r.dev->wait_idle();
    w.own.shutdown();
    own::drop(r.dev->device(), sampler);
}

NXTEST(particles_textures) {
    Rig r;
    REQUIRE(r.make());
    World w(r);
    REQUIRE(w.ok);
    const own::Effects e = even_sky();
    static VkImageView cells, half_bright, grey, square;
    static VkSampler sampler;
    VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sampler = own::make_sampler(r.dev->device(), si);
    REQUIRE(sampler != VK_NULL_HANDLE);
    // Four cells: red, green, blue, white. And one that is dark on its left half.
    cells = r.paint([](uint32_t x, uint32_t y) { return y < 32 ? (x < 32 ? Rgb{1, 0, 0} : Rgb{0, 1, 0}) : x < 32 ? Rgb{0, 0, 1} : Rgb{1, 1, 1}; }, 64, 64).view;
    half_bright = r.paint([](uint32_t x, uint32_t) { return x < 32 ? Rgb{0, 0, 0} : Rgb{1, 1, 1}; }, 64, 64).view;
    grey = r.paint([](uint32_t, uint32_t) { return Rgb{0.6f, 0.3f, 0.5f}; }, 8, 8).view;
    square = r.paint([](uint32_t, uint32_t) { return Rgb{0.36f, 0.09f, 0.25f}; }, 8, 8).view;
    w.texture = [](uint64_t handle) { return handle == 7 ? own::Picture{cells, sampler, 1} : handle == 10 ? own::Picture{grey, sampler, 1} : handle == 11 ? own::Picture{square, sampler, 1} : handle == 8 ? own::Picture{half_bright, sampler, 1} : own::Picture{}; };
    Effect f(0, 2, -5, 4);
    f.kind.map[0] = 7;
    f.kind.look.pictures = 1;
    own::ParticlePicture& p = f.kind.look.picture[0];
    const auto seen = [&](uint32_t x, uint32_t y) {
        const std::vector<uint8_t> px = w.show(with(e, {f}), 10, 0.05f);
        if (px.empty()) return std::string("nothing");
        std::string s;
        for (int i = 0; i < 3; ++i) s += at(px, x, y)[i] > 150 ? "rgb"[i] : '-';
        return s;
    };
    CHECK_EQ(seen(50, 38), std::string("r--"));
    CHECK_EQ(seen(78, 38), std::string("-g-"));
    CHECK_EQ(seen(50, 58), std::string("--b"));
    // One cell at a time, two units of time each. It is 5 now.
    p.cells[0] = p.cells[1] = 2;
    p.patterns = 3;
    p.period = 2;
    p.order[0] = 3;
    p.order[1] = 1;
    p.order[2] = 2;
    CHECK_EQ(seen(60, 40), std::string("rgb"));             // nothing says that it goes on
    p.flags = own::ParticlePicture::kClamp;
    CHECK_EQ(seen(60, 40), std::string("--b"));
    p.flags = own::ParticlePicture::kFit;                   // half of its life of 10
    CHECK_EQ(seen(60, 40), std::string("-g-"));
    p.period = 1;
    p.flags = own::ParticlePicture::kLoop;                  // the sixth
    CHECK_EQ(seen(60, 40), std::string("--b"));
    p.flags = own::ParticlePicture::kRandom;                // of a random number of 0.25
    p.spread = 1;
    CHECK_EQ(seen(60, 40), std::string("rgb"));
    p.spread = 2;
    CHECK_EQ(seen(60, 40), std::string("-g-"));
    p = {};
    p.flags = own::ParticlePicture::kFlipX;
    CHECK_EQ(seen(50, 38), std::string("r--"));
    f.list[0].random[0] = 0.75f;
    CHECK_EQ(seen(50, 38), std::string("-g-"));
    p = {};
    p.shift[0] = 0.5f;                                      // and it goes on by a tenth of itself in each unit of time
    CHECK_EQ(seen(50, 38), std::string("-g-"));
    p.shift[0] = 0;
    p.shift_speed[1] = 0.1f;
    CHECK_EQ(seen(50, 38), std::string("--b"));
    p = {};
    p.turn = 3.14159265f;
    CHECK_EQ(seen(50, 38), std::string("rgb"));
    // A quarter turn goes one way on a plain square and the other way on any other shape, and only there after the part that is covered.
    const auto corners = [&] { return seen(50, 38) + seen(78, 38) + seen(50, 58) + seen(78, 58); };
    p.turn = 3.14159265f / 2;
    CHECK_EQ(corners(), std::string("-g-rgbr----b"));
    p.flags = own::ParticlePicture::kOnShape;
    CHECK_EQ(corners(), std::string("--br--rgb-g-"));
    p.shift[1] = -0.5f;                                     // after the turn: the rows change places
    CHECK_EQ(corners(), std::string("r----b-g-rgb"));
    p.shift[1] = 0;
    p.size[0] = 0.5f;                                       // one column: across before the turn, down after it
    CHECK_EQ(corners(), std::string("--b--brgbrgb"));
    p.flags = 0;
    CHECK_EQ(corners(), std::string("r----br----b"));
    // A part of the picture that has grown too: one column, one column from right to left, no width at all, and more than once.
    struct Grown {
        float size[2], scale[2];
        const char *square, *shape;
    };
    for (const Grown& g : {Grown{{0.5f, 1}, {3, 1}, "-g-rgb-g-rgb", "rgbrgb--b--b"}, Grown{{-0.5f, 1}, {1, 3}, "rgb-g-rgb-g-", "r--r---g--g-"},
                           Grown{{0, 1}, {1.5f, 1.5f}, "r----b-g-rgb", "r--r---g--g-"}, Grown{{1, 3}, {1.25f, 2.5f}, "-g-rgbr----b", "-g-rgb-g-rgb"}}) {
        std::copy_n(g.size, 2, p.size);
        std::copy_n(g.scale, 2, p.scale);
        p.flags = 0;
        CHECK_EQ(corners(), std::string(g.square));
        p.flags = own::ParticlePicture::kOnShape;
        CHECK_EQ(corners(), std::string(g.shape));
    }
    // Laid on by where the surface throws the way from the eye. A mesh whose surface leans half to a side shows a quarter of the picture further that way.
    p = {};
    const auto leaning = [&](float x, float y, float z) {
        f.mesh = std::make_shared<own::ParticleMesh>();
        f.mesh->radius = 0.7072f;
        for (const auto& [px, py] : {std::pair{-0.5f, -0.5f}, {0.5f, -0.5f}, {0.5f, 0.5f}, {-0.5f, -0.5f}, {0.5f, 0.5f}, {-0.5f, 0.5f}})
            f.mesh->triangles.push_back({{px, py, 0}, {x, y, z}, {0.25f, 0.25f}, {255, 255, 255, 255}});
        const std::string s = seen(60, 44);
        f.mesh = nullptr;
        return s;
    };
    f.kind.look.facing = own::ParticleFacing::PlaneXY;
    p.flags = own::ParticlePicture::kOnShape;
    CHECK_EQ(leaning(0.5f, 0.5f, 0.7071f), std::string("r--"));                  // its own place
    p.flags |= own::ParticlePicture::kMirrored;
    CHECK_EQ(leaning(-0.5f, 0.5f, 0.7071f) + leaning(0.5f, 0.5f, 0.7071f) + leaning(-0.5f, -0.5f, 0.7071f) + leaning(0.5f, -0.5f, 0.7071f), std::string("r---g---brgb"));
    CHECK_EQ(leaning(0.5f, 0.5f, -0.7071f), std::string("-g-"));                 // one that looks away counts as one that is seen from the side
    CHECK_EQ(leaning(-0.5f, -0.5f, -0.7071f), std::string("--b"));
    p.scale[0] = p.scale[1] = 2;                                                 // and not as one that looks here
    CHECK_EQ(leaning(0.1f, 0.1f, 0.99f) + leaning(0.1f, 0.1f, -0.99f), std::string("-g-r--"));
    p.scale[0] = p.scale[1] = 1;
    for (uint32_t k = 1; k < 3; ++k) {                                           // the other two textures are laid on in the same way
        f.kind.map[k] = 7;
        f.kind.look.pictures = 1u << k;
        f.kind.look.picture[k].flags = own::ParticlePicture::kOnShape;
        CHECK_EQ(leaning(0.5f, -0.5f, 0.7071f), std::string("r--"));
        f.kind.look.picture[k].flags |= own::ParticlePicture::kMirrored;
        CHECK_EQ(leaning(0.5f, -0.5f, 0.7071f), std::string("rgb"));
        f.kind.look.picture[k] = {};
        f.kind.map[k] = 0;
    }
    f.kind.look.pictures = 1;
    // On a plain square it is half a picture further along.
    f.kind.look.turn = own::ParticleTurn::Y;
    const auto turned = [&](float angle, uint32_t flags) {
        f.list[0].turn[1] = angle;
        p.flags = own::ParticlePicture::kMirrored | flags;
        return seen(62, 44);
    };
    CHECK_EQ(turned(0.6f, 0) + turned(-0.6f, 0), std::string("r---g-"));
    CHECK_EQ(turned(0.6f, own::ParticlePicture::kOnShape) + turned(-0.6f, own::ParticlePicture::kOnShape), std::string("-g-r--"));
    CHECK_EQ(turned(0.6f, own::ParticlePicture::kFlipX) + turned(-0.6f, own::ParticlePicture::kFlipX), std::string("-g-r--"));   // its first random number is 0.75
    f.kind.look.turn = own::ParticleTurn::None;
    f.list[0].turn[1] = 0;
    // On a shape it can keep its size while the particle grows: three times as large shows three times as much of it.
    p.flags = own::ParticlePicture::kOnShape;
    CHECK_EQ(leaning(0, 0, 1), std::string("r--"));                              // its own place, whatever its size
    p.flags |= own::ParticlePicture::kBySizeX;
    f.list[0].size[0] = f.list[0].size[1] = 3;
    CHECK_EQ(leaning(0, 0, 1), std::string("-g-"));
    p.flags = own::ParticlePicture::kOnShape | own::ParticlePicture::kBySizeY;
    CHECK_EQ(leaning(0, 0, 1), std::string("--b"));
    p.flags |= own::ParticlePicture::kBySizeX;
    CHECK_EQ(leaning(0, 0, 1), std::string("rgb"));
    f.list[0].size[0] = 5;
    CHECK_EQ(leaning(0, 0, 1), std::string("--b"));                              // each by its own
    p.flags |= own::ParticlePicture::kFlipX;                                     // first the size, then the other way round
    f.list[0].size[0] = f.list[0].size[1] = 2.4f;
    CHECK_EQ(leaning(0, 0, 1), std::string("--b"));
    f.list[0].size[0] = f.list[0].size[1] = 4;
    f.kind.look.facing = own::ParticleFacing::Screen;
    // The second texture's random cell is by the second random number.
    p = {};
    f.kind.map[1] = 7;
    f.kind.look.pictures = 2;
    f.kind.look.picture[1].cells[0] = f.kind.look.picture[1].cells[1] = 2;
    f.kind.look.picture[1].patterns = 4;
    for (int i = 0; i < 4; ++i) f.kind.look.picture[1].order[i] = i;
    f.kind.look.picture[1].flags = own::ParticlePicture::kRandom;
    float before[4];
    std::copy_n(f.list[0].random, 4, before);
    f.list[0].random[0] = 0.1f;
    f.list[0].random[1] = 0.6f;
    CHECK_EQ(seen(60, 40), std::string("--b"));
    f.kind.look.picture[1] = {};
    // The third is scaled by the first two, though what else is random of it begins with the third.
    f.kind.map[2] = 7;
    f.kind.look.pictures = 4;
    f.kind.look.picture[2].scale_random[0] = f.kind.look.picture[2].scale_random[1] = 2;
    f.list[0].random[0] = f.list[0].random[1] = 0;
    f.list[0].random[2] = 1;
    CHECK_EQ(seen(50, 38), std::string("rgb"));             // three times as large. By the third it would be five times across, and blue
    // Its random cell is by the third. By the first it would be red, by the second green.
    f.kind.look.picture[2] = f.kind.look.picture[0];
    f.kind.look.picture[2].cells[0] = f.kind.look.picture[2].cells[1] = 2;
    f.kind.look.picture[2].patterns = 4;
    for (int i = 0; i < 4; ++i) f.kind.look.picture[2].order[i] = i;
    f.kind.look.picture[2].flags = own::ParticlePicture::kRandom;
    f.list[0].random[0] = 0.1f;
    f.list[0].random[1] = 0.4f;
    f.list[0].random[2] = 0.6f;
    CHECK_EQ(seen(60, 40), std::string("--b"));
    std::copy_n(before, 4, f.list[0].random);
    f.kind.look.picture[2] = {};
    f.kind.look.pictures = 1;
    // One that is moved by the one before it, as that one's inputs say.
    p = {};
    f.list[0].random[0] = 0.25f;
    f.kind.map[0] = 10;
    f.kind.map[1] = 7;
    f.kind.look.pictures = 3;
    f.kind.look.flags = Look::kDistort;
    f.kind.look.distort[0] = 0.5f;
    CHECK_EQ(seen(50, 38), std::string("r--"));             // by a tenth: its red is 0.6
    f.kind.look.color_input[0] = own::ParticleInput::One;
    CHECK_EQ(seen(50, 38), std::string("-g-"));
    f.kind.look.color_input[0] = own::ParticleInput::Own;
    f.kind.look.distort[0] = 0;
    f.kind.look.distort[1] = 0.5f;
    CHECK_EQ(seen(50, 38), std::string("--b"));             // its alpha is 1
    f.kind.look.alpha_input[0] = own::ParticleInput::Other;
    CHECK_EQ(seen(50, 38), std::string("r--"));
    f.kind.look.alpha_input[0] = own::ParticleInput::Own;
    // One that has nothing to move shows itself, from -1 to 1: of 0.6 a third is left.
    f.kind.look.pictures = 1;
    f.kind.look.distort[1] = 0;
    const auto drawn = [&](uint32_t flags, float red, float alpha) {
        f.kind.look.flags = flags;
        f.color(red, 0, 0, alpha);
        return w.show(with(e, {f}), 10, 0.05f);
    };
    const auto same = [&](const std::vector<uint8_t>& a, const std::vector<uint8_t>& b, uint32_t x) {
        for (int k = 0; k < 3; ++k) CHECK(near(at(a, x, 40)[k], at(b, x, 40)[k], 1));
    };
    std::vector<uint8_t> moved = drawn(Look::kDistort, 1, 1), third = drawn(0, 1 / 3.f, 1), plain = drawn(0, 1, 1);
    REQUIRE(!moved.empty() && !third.empty() && !plain.empty());
    same(moved, third, 60);
    CHECK(at(plain, 60, 40)[0] > at(third, 60, 40)[0] + 30);
    f.kind.look.pictures = 0;                               // one without any picture is half as bright
    moved = drawn(Look::kDistort, 1, 1);
    const std::vector<uint8_t> half = drawn(0, 0.5f, 1);
    REQUIRE(!moved.empty() && !half.empty());
    same(moved, half, 60);
    f.kind.look.pictures = 1;
    f.kind.look.alpha_input[0] = own::ParticleInput::Other;  // its alpha too
    moved = drawn(Look::kDistort, 1, 1);
    third = drawn(0, 1 / 3.f, 1 / 3.f);
    REQUIRE(!moved.empty() && !third.empty());
    same(moved, third, 60);
    f.kind.look.alpha_input[0] = own::ParticleInput::Own;
    f.kind.map[2] = 8;                                      // and it is joined with the third as ever
    f.kind.look.pictures = 5;
    moved = drawn(Look::kDistort, 1, 1);
    third = drawn(0, 1 / 3.f, 1);
    REQUIRE(!moved.empty() && !third.empty());
    same(moved, third, 78);
    CHECK(at(moved, 50, 40)[0] < 10);
    f.color(1, 1, 1);
    f.kind.look.pictures = 1;
    f.kind.look.flags = 0;
    // One whose colour is squared.
    p = {};
    f.kind.map[0] = 11;
    const std::vector<uint8_t> want = w.show(with(e, {f}), 10, 0.05f);
    f.kind.map[0] = 10;
    p.flags = own::ParticlePicture::kSquare;
    const std::vector<uint8_t> squared = w.show(with(e, {f}), 10, 0.05f);
    REQUIRE(!want.empty() && !squared.empty());
    for (int k = 0; k < 3; ++k) CHECK(near(at(squared, 60, 40)[k], at(want, 60, 40)[k]));
    f.kind.map[0] = 7;
    // A second one, joined with the first, and as the alpha.
    p = {};
    f.kind.map[1] = 8;
    f.kind.look.pictures = 3;
    CHECK_EQ(seen(78, 38), std::string("-g-"));
    CHECK_EQ(seen(50, 38), std::string("---"));
    f.kind.look.color_mix[0] = own::ParticleMix::Add;
    CHECK_EQ(seen(78, 38), std::string("rgb"));
    CHECK_EQ(seen(50, 38), std::string("r--"));
    f.kind.look.color_input[1] = own::ParticleInput::One;
    f.kind.look.color_mix[0] = own::ParticleMix::Multiply;
    f.kind.look.alpha_input[1] = own::ParticleInput::Other;
    CHECK_EQ(seen(78, 38), std::string("-g-"));
    const std::vector<uint8_t> through = w.show(with(e, {f}), 10, 0.05f);
    REQUIRE(!through.empty());
    CHECK(near(at(through, 50, 38)[1], shown_as(kBehind, e), 2));
    f.kind.look.alpha_test = 4;                             // more than a half, and what passes covers all
    f.kind.look.alpha_limit = 0.5f;
    f.kind.look.flags = Look::kSolid;
    CHECK_EQ(seen(78, 38), std::string("-g-"));
    // One that cannot be read now leaves it out, and only it.
    f.kind.map[1] = 9;
    const Effect other = Effect(0, 2, -6, 2).color(0, 0, 1);
    const std::vector<uint8_t> without = w.show(with(e, {f, other}), 10, 0.05f);
    REQUIRE(!without.empty());
    CHECK(at(without, 60, 48)[2] > 150 && at(without, 60, 48)[1] < 10 && near(at(without, 44, 48)[1], shown_as(kBehind, e), 2));
    r.dev->wait_idle();
    w.own.shutdown();
    own::drop(r.dev->device(), sampler);
}

// What is around gives at least a thousandth, each colour by itself and before anything else is done with it: so it goes with the exposure.
NXTEST(particles_least_light) {
    Rig r;
    REQUIRE(r.make());
    World w(r);
    REQUIRE(w.ok);
    own::Effects e = even_sky();
    e.exposure.fixed = 100;
    Image cube;
    ImageDesc id;
    id.format = VK_FORMAT_R16G16B16A16_SFLOAT;
    id.flags = VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    id.array_layers = 6;
    id.width = id.height = 4;
    REQUIRE(r.dev->create_image(id, &cube) == VK_SUCCESS);
    g_place = cube.view;
    auto light = std::make_shared<own::Light>();
    for (int i = 0; i < 3; ++i) light->sun_color[i] = light->sky_color[i] = light->ground_color[i] = 0;
    light->irradiance = 7;
    w.light = light;
    bool metal = false;
    uint32_t even = 0;
    const auto lit = [&](std::array<float, 3> around) {
        CHECK(r.dev->submit_once([&](VkCommandBuffer cb) {
            own::image_barrier(cb, cube.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                               0, 0, VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, 6);
            const VkClearColorValue color = {{around[0], around[1], around[2], 1}};
            const VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 6};
            vkCmdClearColorImage(cb, cube.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &color, 1, &range);
            own::image_barrier(cb, cube.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                               VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                               VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, 6);
        }));
        Effect f = Effect(0, 2, -5, 4);
        f.kind.look.flags = Look::kLit | Look::kSceneColors;
        f.kind.look.more = even;
        if (metal) {
            f.kind.look.more = Look::kMirrorsAround;
            f.kind.look.metal = 1;
            f.kind.look.roughness = 0.5f;
        }
        const std::vector<uint8_t> px = w.show(with(e, {f}), 10, 0.05f);
        r.dev->wait_idle();
        return px.empty() ? std::array<int, 3>{-1, -1, -1} : std::array<int, 3>{at(px, 50, 48)[0], at(px, 50, 48)[1], at(px, 50, 48)[2]};
    };
    const std::array<int, 3> least = lit({0.001f, 0.001f, 0.001f}), none = lit({0, 0, 0}), one = lit({0.0004f, 0.004f, 0});
    CHECK(least[1] > 20 && least[1] < 200);
    CHECK(none == least);
    CHECK(one[1] > least[1] + 20);
    const std::array<int, 3> green = lit({0.001f, 0.004f, 0.001f});
    CHECK(one == green);
    // One that an even sun shines on takes what is around it, but not the light of the sky and the ground.
    std::fill_n(light->sky_color, 3, 0.02f);
    std::fill_n(light->ground_color, 3, 0.02f);
    const std::array<int, 3> with_sky = lit({0.001f, 0.004f, 0.001f});
    CHECK(with_sky[0] > green[0] + 15 && with_sky[1] > green[1] + 15);
    for (const uint32_t rooms : {0u, uint32_t{Look::kRooms}}) {
        even = Look::kEvenSun | rooms;
        CHECK(lit({0.001f, 0.004f, 0.001f}) == green);
    }
    light->irradiance = 0;                                  // where nobody knows what is around, it is all there is
    even = Look::kEvenSun;
    const std::array<int, 3> alone = lit({0, 0, 0});
    even = 0;
    CHECK(alone[0] > least[0] + 15 && alone == lit({0, 0, 0}));
    light->irradiance = 7;
    std::fill_n(light->sky_color, 3, 0.0f);
    std::fill_n(light->ground_color, 3, 0.0f);
    // The same for what a metal mirrors of the place's other cube.
    metal = true;
    light->surroundings.mirrored = 7;
    const std::array<int, 3> least_seen = lit({0.001f, 0.001f, 0.001f}), none_seen = lit({0, 0, 0}), more_seen = lit({0.004f, 0.004f, 0.004f});
    CHECK(least_seen[1] > 15 && none_seen == least_seen && more_seen[1] > least_seen[1] + 20);
    metal = false;
    light->surroundings.mirrored = 0;
    e.exposure.fixed = 25;
    const std::array<int, 3> darker = lit({0, 0, 0});
    CHECK(darker[1] < least[1] - 10);
    r.dev->wait_idle();
    g_place = VK_NULL_HANDLE;
    r.dev->destroy_image(cube);
}

// Check the game's near and angle fades against the geometry of an invented camera and square.
NXTEST(particles_fade_where_they_are) {
    Rig r;
    REQUIRE(r.make());
    World w(r);
    REQUIRE(w.ok);
    const own::Effects e = even_sky();
    constexpr float kEye[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0.1f, 0, 0, -1, 0};   // at 0
    w.camera = kEye;
    const auto point = [&](const Effect& f, float x, float y) {
        const std::vector<uint8_t> px = w.show(with(e, {f}), 100, 0.05f);
        return px.empty() ? -1000 : int{at(px, static_cast<uint32_t>(64 + 64 * x), static_cast<uint32_t>(48 - 48 * y))[1]};
    };
    // A move along the viewing ray changes depth but leaves projected coordinates alone.
    using Triple = std::array<float, 3>;
    const struct { Triple place; float offset, over; bool same_size; } cases[] = {
        {{0, 0, -8}, 2, 10, false}, {{6, 0, -8}, 4, 10, false}, {{6, 0, -8}, -5, 20, false},
        {{6, 4, -8}, 2, 20, false}, {{6, 4, -8}, 4, 20, false}, {{6, 4, -8}, 0, 20, false}, {{6, 0, -8}, 4, 10, true},
    };
    for (const auto& c : cases) {
        Effect f = Effect(c.place[0], c.place[1], c.place[2], 3).color(0, 0, 0);
        f.kind.look.flags = Look::kTowardsCamera | (c.same_size ? Look::kSameSize : 0);
        f.kind.look.offset = c.offset;
        const float depth = -c.place[2], x = c.place[0] / depth, y = c.place[1] / depth;
        const float moved = depth * (1 - c.offset / particle_test::length(c.place));
        Effect faint = f;
        faint.color(0, 0, 0, std::clamp(moved / c.over, 0.0f, 1.0f));
        f.kind.look.flags |= Look::kNearFade;
        f.kind.look.near_fade[1] = c.over;
        const int is = point(f, x, y), as = point(faint, x, y);
        CHECK(is >= 0 && std::abs(is - as) <= 1);
    }
    // One of which only the depth is moved: the game takes a wrong distance out of that, and some are never seen. The numbers, without a far plane too.
    const auto by_depth = [&](float offset, float over, uint32_t more = 0) {
        Effect f = Effect(0, 0, -8, 3).color(0, 0, 0), faint = f;
        const float distance = -f.list[0].place[2], near_plane = kEye[11];
        const float shift = offset * (more & Look::kOffsetBySize ? f.list[0].size[0] : 1);
        // Move the clip depth toward 1 by the negative fraction shifted, then invert the projection.
        const float z = near_plane / distance;
        const float moved = std::lerp(z, 1.0f, -shift / distance);
        faint.color(0, 0, 0, moved > 0 ? std::min(1.0f, near_plane / (moved * over)) : 0);
        f.kind.look.offset = faint.kind.look.offset = offset;
        f.kind.look.more = faint.kind.look.more = more;
        f.kind.look.flags = Look::kNearFade;
        f.kind.look.near_fade[1] = over;
        const int is = point(f, 0, 0), as = point(faint, 0, 0);
        return is >= 0 && std::abs(is - as) <= 1;
    };
    CHECK(by_depth(0, 10) && by_depth(0.05f, 20) && by_depth(0.09f, 200) && by_depth(-0.1f, 10));
    CHECK(by_depth(0.1f, 10) && by_depth(0.5f, 10));
    CHECK(by_depth(0.03f, 200, Look::kOffsetBySize));
    Effect far = Effect(0, 0, -8, 3).color(0, 0, 0);   // and never fades far away
    far.kind.look.flags = Look::kFarFade;
    far.kind.look.far_fade[0] = 2;
    far.kind.look.far_fade[1] = 6;
    const int gone = point(far, 0, 0);
    far.kind.look.offset = 0.5f;
    CHECK(gone > 50 && point(far, 0, 0) < 5);
    // One that is gone where it stands but not where it is seen, and the other way round.
    Effect behind = Effect(0, 0, -4, 3).color(0, 0, 0);
    behind.kind.look.flags = Look::kTowardsCamera | Look::kNearFade;
    behind.kind.look.near_fade[0] = 5;
    behind.kind.look.near_fade[1] = 6;
    const int none = point(behind, 0, 0);
    behind.kind.look.offset = -4;
    CHECK(point(behind, 0, 0) < 5);
    behind.list[0].place[2] = -8;
    behind.kind.look.offset = 4;
    CHECK(none > 50 && point(behind, 0, 0) == none);
    // By the angle, worked out at the corners: how a square is turned counts, and not only which way it faces.
    constexpr float sixth = 1.04719755f;
    constexpr Triple turns[] = {{}, {sixth, 0, 0}, {0, sixth, 0}, {0, 1.4f, 0}};
    // A narrow picture, so that the corners are far enough apart to be looked at one by one.
    constexpr float kNarrow[16] = {8, 0, 0, 0, 0, 8, 0, 0, 0, 0, 0, 0.1f, 0, 0, -1, 0};
    w.camera = kNarrow;
    for (const auto& c : turns) {
        Effect f = Effect(0, 0, -5, 1).color(0, 0, 0);
        f.kind.look.flags = Look::kCornerAngleFade;
        f.kind.look.angle_fade[0] = 0.2f;
        f.kind.look.angle_fade[1] = 0.8f;
        f.kind.look.turn = own::ParticleTurn::Xyz;
        std::copy_n(c.data(), 3, f.list[0].turn);
        using namespace particle_test;
        const auto turn = [&](Triple v) { return rotate(rotate(v, 0, c[0]), 1, c[1]); };
        const Triple normal = turn({0, 0, 1});
        Effect whole = f;
        whole.kind.look.flags = 0;
        for (int i = 0; i < 4; ++i) {
            const Triple corner = turn({i & 1 ? 0.5f : -0.5f, i & 2 ? 0.5f : -0.5f, 0});
            const Triple at = add(corner, {0, 0, -5});
            const float cosine = std::abs(dot(normal, unit(at)));
            const float x = 0.93f * 8 * at[0] / -at[2], y = 0.93f * 8 * at[1] / -at[2];   // a little inside of the corner
            Effect faint = whole;
            faint.color(0, 0, 0, smooth((cosine - 0.2f) / 0.6f));
            const int is = point(f, x, y), as = point(faint, x, y);
            CHECK(is >= 0 && std::abs(is - as) <= 4);  // the others mix in a little there
        }
    }
    w.camera = nullptr;
}

// As in the game, opaque particles are clipped as a whole at the alpha and fade limits.
NXTEST(particles_solid) {
    Rig r;
    REQUIRE(r.make());
    World w(r);
    REQUIRE(w.ok);
    const own::Effects e = even_sky();
    const auto thing = [](float alpha) {
        Effect f = Effect(0, 2, -5, 4).color(0.2f, 0.4f, 0.6f, alpha);
        f.kind.look.flags = Look::kSolid;
        return f;
    };
    const auto show = [&](const Effect& f) { return w.show(with(e, {f}), 10, 0.05f); };
    const std::vector<uint8_t> none = w.show(e, 10, 0.05f), all = w.show(with(e, {Effect(0, 2, -5, 4).color(0.2f, 0.4f, 0.6f)}), 10, 0.05f);
    REQUIRE(!none.empty() && !all.empty() && none != all);
    // Without a test it is all there, whatever its alpha and its emitter's fade are.
    for (const float alpha : {1.0f, 0.25f, 0.0f}) CHECK(show(thing(alpha)) == all);
    Effect faded = thing(1);
    faded.emitter.fade = 0;
    CHECK(show(faded) == all);
    // With one it is there where the alpha is above the limit, and then whole.
    for (float alpha : {0.6f, 0.51f, 0.5f, 0.4f}) {
        Effect f = thing(alpha);
        f.kind.look.alpha_test = 4;
        f.kind.look.alpha_limit = 0.5f;
        CHECK(show(f) == (alpha > f.kind.look.alpha_limit ? all : none));
    }
    // Where nothing of it is left near the camera or far away it is gone, and before that all there. The same for a blend that gives its colour whole.
    // One that is moved towards the camera goes by where it is then, which only the graphics card knows.
    for (const auto& [solid, towards] : {std::pair{true, 0.0f}, {false, 0.0f}, {true, 0.01f}, {false, 0.01f}})
        for (const auto& [flag, from, to] : {std::tuple{Look::kNearFade, 5.5f, 7.0f}, {Look::kNearFade, 4.0f, 6.0f}, {Look::kFarFade, 3.0f, 4.5f},
                                             {Look::kFarFade, 4.0f, 6.0f}, {Look::kNearFade, 6.0f, 5.5f}}) {
            Effect f = thing(solid ? 1.0f : 0.0f);
            if (!solid) f.kind.look.flags = 0, f.blend(Blend::Whole);
            f.kind.look.offset = towards;
            if (towards > 0) f.kind.look.flags |= Look::kTowardsCamera;
            const std::vector<uint8_t> open = show(f);
            CHECK(open != none);
            f.kind.look.flags |= flag;
            float* const range = flag == Look::kNearFade ? f.kind.look.near_fade : f.kind.look.far_fade;
            range[0] = from;
            range[1] = to;
            const float depth = -f.list[0].place[2] - towards;
            const float share = (depth - from) / (to - from);
            const bool there = flag == Look::kNearFade ? share > 0 : share < 1;
            CHECK(show(f) == (there ? open : none));
        }
    // A band that begins where nothing is left of it only fades there. Its pieces stay between their own points.
    own::Effects one = with(e, {Effect(0, 2, -5, 1).color(0, 0, 0)});
    auto p = std::make_shared<own::Particles>(*one.particles);
    auto kind = std::make_shared<own::ParticleKind>(*p->kinds[0]);
    kind->look.flags = Look::kNearFade;
    kind->look.near_fade[0] = 4;
    kind->look.near_fade[1] = 6;
    p->kinds[0] = kind;
    p->emitters[0].count = 0;
    p->emitters[0].bands = 1;
    own::ParticleBand band;
    band.count = 2;
    band.axis[2] = 1;
    p->bands = {band};
    for (const float at : {0.0f, 1.0f}) p->band_points.push_back({{-1 + 2 * at, 1, -3 - 4 * at}, 1, {0.5f, 0, -0.9f}, at, {-1, 0, 0}, 0, {at, at, at}, 0});
    one.particles = p;
    const std::vector<uint8_t> px = w.show(one, 10, 0.05f);
    REQUIRE(!px.empty());
    size_t above = 0, seen = 0;
    for (uint32_t y = 0; y < kH; ++y)
        for (uint32_t x = 0; x < kW; ++x) (y < 40 ? above : seen) += std::abs(int{at(px, x, y)[1]} - int{at(none, x, y)[1]}) > 3;
    CHECK(above == 0 && seen > 10);
}

// Those that show the picture behind them from another place. Without a texture the way is a hundredth of `distort` in both directions, 25 times that
// over the distance: here a fifth of the picture for a distort of 4 at a distance of 5. The wall goes from 51 to 77 across and from 38 to 58 down.
NXTEST(particles_bend) {
    Rig r;
    REQUIRE(r.make());
    World w(r);
    REQUIRE(w.ok);
    // The sky is far brighter than the wall, and the curve works on the picture's own colours.
    constexpr float kSky = 600 / kUnit;
    own::Effects e = even_sky();
    e.sky.ramp = {{600, 600, 600}, {600, 600, 600}};
    e.tone.wide = false;
    const auto bend = [](float x, float y, float distance = 5, float size = 4) {
        Effect f(0, 2, -distance, size);
        f.kind.look.flags = Look::kBend;
        f.kind.look.distort[0] = x;
        f.kind.look.distort[1] = y;
        return f;
    };
    const auto same = [](const std::vector<uint8_t>& a, uint32_t ax, uint32_t ay, const std::vector<uint8_t>& b, uint32_t bx, uint32_t by) {
        for (int i = 0; i < 3; ++i)
            if (!near(at(a, ax, ay)[i], at(b, bx, by)[i])) return false;
        return true;
    };
    const std::vector<uint8_t> plain = w.show(e, 10, 2), upside = w.show(e, 10, 2, false);
    REQUIRE(!plain.empty() && !upside.empty());
    REQUIRE(!same(plain, 64, 48, plain, 85, 48));
    const auto still = w.show(with(e, {bend(0, 0)}), 10, 2);
    REQUIRE(!still.empty());
    CHECK(same(still, 64, 48, plain, 64, 48) && same(still, 45, 48, plain, 45, 48));
    const auto across = w.show(with(e, {bend(4, 0)}), 10, 2);
    REQUIRE(!across.empty());
    CHECK(same(across, 45, 48, plain, 64, 48) && same(across, 64, 48, plain, 85, 48) && same(across, 30, 48, plain, 30, 48));
    // Up and down stay what they are when the first row is the bottom.
    const auto down = w.show(with(e, {bend(0, 4)}), 10, 2), other_way = w.show(with(e, {bend(0, 4)}), 10, 2, false);
    REQUIRE(!down.empty() && !other_way.empty());
    CHECK(same(down, 64, 32, plain, 64, 48) && same(down, 64, 50, plain, 85, 48));
    CHECK(same(other_way, 64, 63, upside, 64, 48) && same(other_way, 64, 45, upside, 85, 48));
    // Twice as far away it goes half as far, unless it goes by the screen.
    const auto far_one = w.show(with(e, {bend(8, 0, 9.9f, 8)}), 10, 2);
    Effect by_screen = bend(20, 0);
    by_screen.kind.look.flags |= Look::kBendScreen;
    const auto screen = w.show(with(e, {by_screen}), 10, 2);
    REQUIRE(!far_one.empty() && !screen.empty());
    CHECK(same(far_one, 45, 48, plain, 64, 48) && same(screen, 45, 48, plain, 64, 48) && same(screen, 64, 48, plain, 85, 48));
    // Added to itself, tinted, with any exposure, and in the working primaries grey stays grey.
    const auto twice = w.show(with(e, {bend(4, 0).blend(Blend::Add)}), 10, 2);
    REQUIRE(!twice.empty());
    CHECK(near(at(twice, 85, 48)[0], shown_as(2 * kSky, e), 3));
    own::Effects bright = e;
    bright.exposure.fixed = 2;
    bright.tone.wide = true;
    const auto red = w.show(with(e, {bend(4, 0).color(1, 0.5f, 0)}), 10, 2), exposed = w.show(with(bright, {bend(4, 0)}), 10, 2), before = w.show(bright, 10, 2);
    REQUIRE(!red.empty() && !exposed.empty() && !before.empty());
    CHECK(near(at(red, 70, 48)[0], shown_as(kSky, e), 12) && at(red, 70, 48)[2] < 12);
    CHECK(same(exposed, 45, 48, before, 64, 48) && same(exposed, 64, 48, before, 85, 48));
    // The picture is the one before all particles, and one that does not look at it is drawn as others are.
    Effect spot(0.5f, 2, -5, 0.5f);
    spot.color(1, 0, 0);
    const auto without = w.show(with(e, {spot, bend(4, 0, 4)}), 10, 0.2f);
    REQUIRE(!without.empty());
    CHECK(at(without, 38, 48)[1] > 100);
    Effect own_color = bend(4, 0).color(0, 1, 0);
    own_color.kind.look.color_from = own::ParticleColor::First;
    const auto green = w.show(with(e, {own_color}), 10, 2);
    REQUIRE(!green.empty());
    CHECK(at(green, 64, 48)[1] > 200 && at(green, 64, 48)[0] < 5);
    // Beside the game's picture: what it would take from there it takes from the edge.
    const auto split = w.show(with(e, {bend(4, 0)}), 10, 2, true, true), half = w.show(e, 10, 2, true, true);
    REQUIRE(!split.empty() && !half.empty());
    CHECK(same(split, 60, 48, half, 61, 48));
    // With fog, which goes on before.
    own::Effects fog = e;
    fog.fog.ramp = {{0, 0, 480}, {0, 0, 480}};
    fog.fog.end = 20;
    const auto misty = w.show(fog, 10, 2), through = w.show(with(fog, {bend(4, 0)}), 10, 2);
    REQUIRE(!misty.empty() && !through.empty());
    CHECK(!same(misty, 64, 48, plain, 64, 48) && same(through, 45, 48, misty, 64, 48));

    // Texture 0 says where to and its alpha how far, the others give the colour. The way back from 0.5, 0.5 is none.
    static VkImageView way, half_alpha;
    static VkSampler sampler;
    VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sampler = own::make_sampler(r.dev->device(), si);
    REQUIRE(sampler != VK_NULL_HANDLE);
    way = r.paint([](uint32_t, uint32_t) { return Rgb{1, 0.5f, 0}; }, 8, 8).view;
    half_alpha = r.paint([](uint32_t, uint32_t) { return Rgb{0.5f, 0, 1}; }, 8, 8).view;
    w.texture = [](uint64_t handle) { return handle == 7 ? own::Picture{way, sampler, 1} : handle == 8 ? own::Picture{half_alpha, sampler, 1} : own::Picture{}; };
    Effect f = bend(0.04f, 0.04f);                          // 25 times that over 5
    f.kind.look.pictures = 1;
    f.kind.map[0] = 7;
    const auto one = w.show(with(e, {f}), 10, 2);
    f.kind.look.alpha_input[0] = own::ParticleInput::Inverse;   // 0: it does not go anywhere, and it is still seen
    const auto none = w.show(with(e, {f}), 10, 2);
    f.kind.look.alpha_input[0] = own::ParticleInput::Own;
    f.kind.look.pictures = 3;
    f.kind.map[1] = 8;
    f.kind.look.alpha_input[1] = own::ParticleInput::Other;     // red: a half of it is seen
    f.kind.look.color_input[1] = own::ParticleInput::One;
    const auto weak = w.show(with(e, {f}), 10, 2);
    REQUIRE(!weak.empty());
    f.kind.look.flags |= Look::kBendAll;                        // and it goes half as far
    const auto near_by = w.show(with(e, {f}), 10, 2);
    REQUIRE(!one.empty() && !none.empty() && !near_by.empty());
    CHECK(same(one, 45, 48, plain, 64, 48) && same(one, 64, 48, plain, 85, 48));
    CHECK(same(none, 45, 48, plain, 45, 48) && same(none, 64, 48, plain, 64, 48));
    const int wall = at(plain, 64, 48)[1], sky = at(plain, 85, 48)[1];
    CHECK(at(weak, 45, 48)[1] > wall + 5 && at(weak, 45, 48)[1] < sky - 5);
    CHECK(same(near_by, 60, 48, plain, 64, 48) && same(near_by, 80, 48, plain, 85, 48));
    f.kind.look.flags |= Look::kNormalMap;                      // also when that texture has normals. Then its alpha does nothing else
    const auto normals = w.show(with(e, {f}), 10, 2);
    REQUIRE(!normals.empty());
    CHECK(same(normals, 60, 48, plain, 64, 48) && same(normals, 80, 48, plain, 85, 48));
    r.dev->wait_idle();
    w.own.shutdown();
    own::drop(r.dev->device(), sampler);
}

// A crowd's flat people: which cell and moment of the picture each shows, their colours, and that they face the camera wherever it looks.
NXTEST(crowds) {
    Rig r;
    REQUIRE(r.make());
    own::pipeline_result_for_test = [](const char* name) { return std::string_view(name) == "crowd, with surfaces" ? VK_ERROR_UNKNOWN : VK_SUCCESS; };
    World w(r);
    own::pipeline_result_for_test = nullptr;
    REQUIRE(w.ok);
    // Two moments of 4 x 2 cells. In the first a cell's red is its column and its green its row, the second is blue. The right half of a cell is empty.
    constexpr uint32_t kCell = 16, kWide = 4 * kCell, kHigh = 2 * kCell;
    static VkImageView color, bump;
    static VkSampler sampler;
    const auto layers = [&](auto texel, Image& image) {
        Buffer b;
        ImageDesc id;
        id.width = kWide;
        id.height = kHigh;
        id.array_layers = 2;
        id.format = VK_FORMAT_R16G16B16A16_SFLOAT;
        id.create_view = false;
        id.name = "own test layers";
        if (r.dev->create_buffer(VkDeviceSize{kWide} * kHigh * 16, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, MemoryUse::Upload, &b, "own test layers") != VK_SUCCESS ||
            r.dev->create_image(id, &image) != VK_SUCCESS) return VkImageView{};
        auto* px = static_cast<uint16_t*>(b.mapped);
        for (uint32_t l = 0; l < 2; ++l)
            for (uint32_t y = 0; y < kHigh; ++y)
                for (uint32_t x = 0; x < kWide; ++x)
                    for (const float f : texel(x, y, l)) *px++ = half(f);
        r.dev->flush_buffer(b);
        r.dev->submit_once([&](VkCommandBuffer cb) {
            own::image_barrier(cb, image.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                               VK_PIPELINE_STAGE_2_TRANSFER_BIT, 0, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, 2);
            VkBufferImageCopy copy = {};
            copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 2};
            copy.imageExtent = {kWide, kHigh, 1};
            vkCmdCopyBufferToImage(cb, b.buffer, image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
            own::image_barrier(cb, image.image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                               VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, 2);
        });
        r.dev->destroy_buffer(b);
        VkImageViewCreateInfo vi = {VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = image.image;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
        vi.format = id.format;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 2};
        VkImageView v = VK_NULL_HANDLE;
        vkCreateImageView(r.dev->device(), &vi, nullptr, &v);
        return v;
    };
    Image images[5];
    VkImageView views[5];
    views[0] = layers([](uint32_t x, uint32_t y, uint32_t l) {
        const float there = x % kCell < kCell / 2 ? 1.0f : 0.0f;
        return l ? std::array{0.0f, 0.0f, 1.0f, there} : std::array{static_cast<float>(x / kCell) / 3, static_cast<float>(y / kCell), 0.0f, there};
    }, images[0]);
    const float shares[4] = {1.0f, 0.7f, 0.5f, 0.2f};
    for (int i = 0; i < 4; ++i) views[1 + i] = layers([&](uint32_t, uint32_t, uint32_t) { return std::array{0.5f, 0.5f, 1.0f, shares[i]}; }, images[1 + i]);
    VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sampler = own::make_sampler(r.dev->device(), si);
    REQUIRE(sampler != VK_NULL_HANDLE && std::ranges::all_of(views, [](VkImageView v) { return v != VK_NULL_HANDLE; }));
    color = views[0];
    bump = views[1];
    w.texture = [](uint64_t handle) {
        return handle == 7 ? own::Picture{VK_NULL_HANDLE, sampler, 1, 0, VK_NULL_HANDLE, color} : handle == 8 ? own::Picture{VK_NULL_HANDLE, sampler, 1, 0, VK_NULL_HANDLE, bump}
             : handle == 6 ? own::Picture{bump, sampler, 1} : own::Picture{};
    };
    own::Effects e = even_sky();
    e.sky.ramp = {{0, 0, 0}, {0, 0, 0}};
    e.tone.wide = false;
    own::Crowd crowd;
    crowd.color = 7;
    crowd.normal = 8;
    crowd.size[0] = crowd.size[1] = 4;
    crowd.columns = 4;
    crowd.rows = 2;
    crowd.pictures = 2;
    crowd.speed = 0.1f;
    // One at (x, y, z), turned by so many whole turns.
    const auto show = [&](float x, float y, float z, float turn = 0, float start = 0, bool top_first = true) {
        own::CrowdPerson p;
        p.world[3] = x;
        p.world[7] = y;
        p.world[11] = z;
        p.colors[0][3] = turn;
        p.colors[2][3] = start;
        for (int i = 0; i < 3; ++i) p.colors[i][i] = 1;
        static uint64_t stamp = 0;
        crowd.stamp = ++stamp;
        crowd.people = std::make_shared<const std::vector<own::CrowdPerson>>(1, p);
        w.crowds = {crowd};
        return w.show(e, 20, 0.01f, top_first);
    };
    // What is seen left of the middle, as red, green and blue that are there or not. 128 pixels are 10 wide at a distance of 5.
    const auto seen = [&](const std::vector<uint8_t>& px, uint32_t x = 54, uint32_t y = 48) {
        if (px.empty()) return std::string("nothing drawn");
        const uint8_t* p = at(px, x, y);
        return std::string(p[0] > 75 ? "r" : "") + (p[1] > 75 ? "g" : "") + (p[2] > 75 ? "b" : "");
    };
    // Its pipeline for the surface images was refused: a view that has them is drawn without, and nobody is missing.
    w.surfaces.corners = {0.5f, 0.05f, 1, 1, 0, 1};
    CHECK(seen(show(0, 2, -5)).starts_with("r"));
    CHECK(own::part_unavailable("surfaces"));
    own::set_failed_parts(0);
    w.surfaces = {};
    const auto red = [&](float turn) { const auto px = show(0, 2, -5, turn); return px.empty() ? -1 : int(at(px, 54, 48)[0]); };
    // Straight before the camera at its height: the second row from below, which is the upper half of the picture. The camera is at +z of it: the
    // first column, half a cell back, is the last. A quarter turn is one column.
    const int c0 = red(0.126f), c1 = red(0.376f), c2 = red(0.626f), c3 = red(0.876f);
    CHECK(c0 < 75 && c1 > 75 && c2 > c1 + 15 && c3 > c2 + 15 && red(0) == c3 && red(1.126f) == c0);
    CHECK(seen(show(0, 1.9f, -5, 0.126f)) == "" && seen(show(0, 2.1f, -5, 0.126f)) == "g");   // seen from above, and from below
    // Its right half is empty, also the other way up, and what is in it is where it is: 4 wide and high.
    for (const bool top_first : {true, false}) {
        const auto px = show(0, 2, -5, 0, 0, top_first);
        CHECK(seen(px).starts_with("r") && seen(px, 74) == "" && seen(px, 40).starts_with("r") && seen(px, 36) == "" && seen(px, 54, 31).starts_with("r") && seen(px, 54, 26) == "");
    }
    // The movement: its second picture after ten sixtieths, at once for one that starts there, and round again.
    w.time = 11 / 60.0f;
    CHECK(seen(show(0, 2, -5)) == "b" && seen(show(0, 2, -5, 0, 1)).starts_with("r"));
    w.time = 21 / 60.0f;
    CHECK(seen(show(0, 2, -5)).starts_with("r") && seen(show(0, 2, -5, 0, 1)) == "b");
    w.time = 7200 + 31 / 60.0f;                        // two hours later
    CHECK(seen(show(0, 2, -5)) == "b");
    w.time = 0;
    // Drawn into the images for dark corners too, they look the same: nothing is near them.
    const auto alone = show(0, 2, -5);
    w.surfaces.corners = {0.5f, 0.05f, 1, 1, 0, 1};
    const auto shaded = show(0, 2, -5);
    w.surfaces = {};
    REQUIRE(!alone.empty() && !shaded.empty());
    CHECK(near(at(shaded, 54, 48)[0], at(alone, 54, 48)[0], 2) && seen(shaded, 74) == "" && seen(shaded, 36) == "");
    // The colours of one's own, by the share in the second picture.
    const std::string own_colors[4] = {"r", "r", "g", "b"};
    for (int i = 0; i < 4; ++i) {
        bump = views[1 + i];
        CHECK(seen(show(0, 2, -5, 0.626f)) == own_colors[i]);
        if (i == 1) CHECK(at(show(0, 2, -5, 0.126f), 54, 48)[0] > 75);   // where the picture itself has none
    }
    bump = views[1];
    // A camera that looks down: the picture leans with it and keeps its size in the middle.
    const float s = std::sqrt(0.5f);
    const float down[16] = {1, 0, 0, 0, 0, s, -s, -2 * s, 0, 0, 0, 0.1f, 0, -s, -s, 2 * s};
    w.camera = down;
    const auto px = show(0, 2 - 5 * s, -5 * s, 0.5f);
    CHECK(seen(px) == "r");
    CHECK(seen(px, 40, 31) != "" && seen(px, 40, 64) != "" && seen(px, 40, 26) == "" && seen(px, 40, 69) == "");
    w.camera = nullptr;
    // One without its pictures, and one without people.
    crowd.normal = 9;
    CHECK(seen(show(0, 2, -5)) == "");
    crowd.normal = 6;                                  // it is there, but it is no picture with layers
    CHECK(seen(show(0, 2, -5)) == "" && w.own.stats().dropped == 1);
    // With nothing else in the view, not even a wall, that is no picture of ours. With them it is one.
    w.solid = false;
    CHECK(show(0, 2, -5).empty() && w.own.stats().dropped == 1);
    crowd.normal = 8;
    CHECK(seen(show(0, 2, -5)).starts_with("r") && w.own.stats().dropped == 0);
    w.solid = true;
    crowd.people = nullptr;
    w.crowds = {crowd};
    CHECK(!w.show(e, 20, 0.01f).empty());
    // More of them than are drawn.
    show(0, 2, -5);
    w.crowds.assign(own::kMostCrowds + 3, crowd);
    show(0, 2, -5);
    for (uint32_t i = 0; i < own::kMostCrowds + 3; ++i) w.crowds.push_back(w.crowds[0]);
    CHECK(seen(w.show(e, 20, 0.01f)).starts_with("r"));
    CHECK_EQ(w.own.stats().dropped, 4u);               // one each
    r.dev->wait_idle();
    w.own.shutdown();
    own::drop(r.dev->device(), sampler);
    for (int i = 0; i < 5; ++i) {
        vkDestroyImageView(r.dev->device(), views[i], nullptr);
        r.dev->destroy_image(images[i]);
    }
}

// Nothing to draw, data that makes no sense, and much of it. With fog, a camera jitter and an upscaler the same path is taken with other targets.
NXTEST(particles_limits) {
    Rig r;
    REQUIRE(r.make());
    World w(r);
    REQUIRE(w.ok);
    const own::Effects e = even_sky();
    const std::vector<uint8_t> none = w.show(e, 10, 2);
    REQUIRE(!none.empty());
    const float inf = std::numeric_limits<float>::infinity(), nan = std::numeric_limits<float>::quiet_NaN();
    CHECK(w.show(with(e, {}), 10, 2) == none);
    std::vector<Effect> bad;
    for (int i = 0; i < 9; ++i) bad.push_back(Effect(0, 2, -5, 4));
    bad[0].list.clear();
    bad[1].list[0].size[0] = nan;
    bad[2].list[0].place[1] = inf;
    bad[3].list[0].life = 2;                                // it ended
    bad[4].list[0].born = 7;                                // or is still to come
    bad[5].emitter.color[0][3] = nan;
    bad[6].mesh = std::make_shared<own::ParticleMesh>();
    bad[7].list[0].size[0] = bad[7].list[0].size[1] = bad[7].list[0].size[2] = 0;
    bad[8].emitter.axes.fill(nan);
    for (const Effect& f : bad) CHECK(w.show(with(e, {f}), 10, 2) == none);
    own::Effects beyond = with(e, {Effect(0, 2, -5, 4)}), without = beyond;
    auto p = std::make_shared<own::Particles>(*beyond.particles);
    p->emitters[0].count = 100;
    beyond.particles = p;
    CHECK(w.show(beyond, 10, 2) == none);
    p = std::make_shared<own::Particles>(*without.particles);
    p->kinds[0] = nullptr;
    without.particles = p;
    CHECK(w.show(without, 10, 2) == none);
    Effect odd(0, 2, -5, 4);                                // settings that divide by nothing. Only that it ends well
    odd.kind.look.keys[0] = 99;
    odd.kind.look.wave = own::ParticleWave::Sine;
    odd.kind.look.wave_period = 0;
    odd.kind.look.flags = 0xffff;
    odd.kind.look.soft = 0;
    odd.kind.look.turn_drag = 0;
    odd.kind.look.turn = own::ParticleTurn::Xyz;
    odd.kind.drag = 0;
    odd.kind.moves = true;
    CHECK(!w.show(with(e, {odd}), 10, 2).empty());

    // Fog is under them, not on them.
    own::Effects fog = e;
    fog.fog.ramp = {{0, 0, 480}, {0, 0, 480}};
    fog.fog.start = 1;
    fog.fog.end = 2;
    const std::vector<uint8_t> clear = w.show(with(fog, {Effect(0, 2, -5, 4).color(0.4f, 0, 0)}), 10, 9);
    REQUIRE(!clear.empty());
    CHECK(near(at(clear, 50, 48)[0], shown_as(0.4f, e), 25) && at(clear, 50, 48)[2] < 10 && at(clear, 20, 48)[2] > 100);
    // The game's half of the split view stays as it is.
    const std::vector<uint8_t> split = w.show(with(e, {Effect(0, 2, -5, 40).color(1, 0, 0)}), 10, 2, true, true);
    REQUIRE(!split.empty());
    CHECK(at(split, 30, 48)[0] > 150 && at(split, 100, 48)[0] == 0 && at(split, 100, 48)[1] == 255);

    // Many, with more and more meshes, so that all buffers grow while frames are in flight.
    std::vector<std::shared_ptr<own::ParticleMesh>> meshes;
    for (int i = 0; i < 12; ++i) {
        auto m = std::make_shared<own::ParticleMesh>();
        m->radius = 1;
        for (int t = 0; t < 3000 * (i + 1); ++t) m->triangles.push_back({{t % 3 == 1 ? 0.5f : -0.5f, t % 3 == 2 ? 0.5f : -0.5f, 0}, {0, 0, 1}, {0, 0}, {255, 255, 255, 255}});
        meshes.push_back(m);
        auto all = std::make_shared<own::Particles>();
        for (int k = 0; k <= i; ++k) {
            own::ParticleEmitter& to = all->emitters.emplace_back();
            to.kind = static_cast<uint32_t>(k);
            all->kinds.push_back(std::make_shared<own::ParticleKind>());
            all->meshes.push_back(meshes[k]);
            if (k % 2) to.mesh = static_cast<uint32_t>(k);
            to.time = 5;
            to.color[0][0] = 0;
            to.first = static_cast<uint32_t>(all->particles.size());
            to.count = k % 2 ? 3 : 1500;
            for (uint32_t n = 0; n < to.count; ++n) all->particles.push_back(Effect((n % 40) * 0.1f - 2, 2, -4.0f - n * 0.001f, 0.5f).list[0]);
        }
        own::Effects many = e;
        many.particles = all;
        const std::vector<uint8_t> px = w.show(many, 10, 0.2f);
        REQUIRE(!px.empty());
        CHECK(at(px, 64, 48)[1] > 150 && at(px, 64, 48)[0] < 40);   // the wide space gives bright colours a little of the others
    }
}

// Placed by the thread that reads they give the same picture, byte for byte.
NXTEST(particles_beside) {
    Rig r;
    REQUIRE(r.make());
    static VkImageView cells;
    static VkSampler sampler;
    static bool there;
    VkSamplerCreateInfo si = {VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sampler = own::make_sampler(r.dev->device(), si);
    REQUIRE(sampler != VK_NULL_HANDLE);
    cells = r.paint([](uint32_t x, uint32_t y) { return y < 32 ? (x < 32 ? Rgb{1, 0, 0} : Rgb{0, 1, 0}) : x < 32 ? Rgb{0, 0, 1} : Rgb{1, 1, 1}; }, 64, 64).view;
    const own::ResolveTexture texture = [](uint64_t handle) { return handle == 7 || (handle == 8 && there) ? own::Picture{cells, sampler, 1} : own::Picture{}; };
    struct Beside {
        explicit Beside(bool on) {
            own::particles_beside_for_test = on;
            if (on) (void)own::start_reading([](own::Reading&) {});   // so that the thread is there
            own::finish_readings(false);
        }
        ~Beside() {
            own::particles_beside_for_test = false;
            own::stop_readings();
        }
    };
    const own::Effects e = even_sky();
    Effect plain(-1.5f, 2, -5, 2), pictured(1.5f, 2, -6, 3), lost(0, 3, -4, 2), flows(0, 1, -4, 2), bends(0, 2, -3, 0.5f);
    plain.color(1, 0.2f, 0.1f, 0.5f);
    pictured.kind.map[0] = 7;
    pictured.kind.look.pictures = 1;
    lost.kind.map[0] = 8;                    // cannot always be read
    lost.kind.look.pictures = 1;
    flows.kind.look.more = Look::kFlow;      // without the picture that it flows by: left out
    bends.kind.map[0] = 7;
    bends.kind.look.pictures = 1;
    bends.kind.look.flags |= Look::kBend;
    const auto many = [&](int meshes) {      // more in each picture, so that the buffers grow
        auto all = std::make_shared<own::Particles>();
        for (int k = 0; k <= meshes; ++k) {
            auto m = std::make_shared<own::ParticleMesh>();
            m->radius = 1;
            for (int t = 0; t < 3000 * (k + 1); ++t) m->triangles.push_back({{t % 3 == 1 ? 0.5f : -0.5f, t % 3 == 2 ? 0.5f : -0.5f, 0}, {0, 0, 1}, {0, 0}, {255, 255, 255, 255}});
            all->meshes.push_back(m);
            own::ParticleEmitter& to = all->emitters.emplace_back();
            to.kind = static_cast<uint32_t>(k);
            auto kind = std::make_shared<own::ParticleKind>();
            if (k % 3 == 1) kind->map[0] = 7, kind->look.pictures = 1;
            all->kinds.push_back(kind);
            if (k % 2) to.mesh = static_cast<uint32_t>(k);
            to.time = 5;
            to.color[0][k % 3] = 0;
            to.first = static_cast<uint32_t>(all->particles.size());
            to.count = k % 2 ? 3 : 1500;
            for (uint32_t n = 0; n < to.count; ++n) all->particles.push_back(Effect((n % 40) * 0.1f - 2, 1.5f + 0.1f * k, -4.0f - n * 0.001f, 0.2f).list[0]);
        }
        own::Effects out = e;
        out.particles = all;
        return out;
    };
    const std::vector<own::Effects> scenes = {e, with(e, {plain}), with(e, {plain, pictured, bends, flows}), with(e, {pictured, lost, plain}), with(e, {lost, flows}), many(1), many(4), many(9), with(e, {flows})};
    std::vector<std::vector<uint8_t>> shots[2];
    for (const bool on : {false, true}) {
        const Beside beside(on);
        World w(r);                          // each with buffers and textures of its own
        REQUIRE(w.ok);
        w.texture = texture;
        for (const bool now : {false, true}) {
            there = now;
            for (const own::Effects& s : scenes) {
                shots[on].push_back(w.show(s, 10, 0.5f));
                REQUIRE(!shots[on].back().empty());
                // Not in the picture after one in which a texture could not be read.
                const bool lacks = !now && s.particles && std::ranges::any_of(s.particles->kinds, [](const auto& k) { return k->map[0] == 8; });
                CHECK_EQ(w.own.stats().beside, on && !lacks ? 1u : 0u);
            }
        }
        own::LightSheet sheet;               // light behind a weapon has a look of its own, after those of the kinds
        sheet.picture = 7;
        for (int n = 0; n < 6; ++n) sheet.lines.push_back({{-2.0f + n * 0.5f, 1, -5}, {-2.0f + n * 0.5f, 3, -5}, n * 0.2f});
        w.sheets = {sheet};
        shots[on].push_back(w.show(scenes[2], 10, 0.5f));
        shots[on].push_back(w.show(with(e, {}), 10, 0.5f));
    }
    REQUIRE(shots[0].size() == shots[1].size());
    for (size_t i = 0; i < shots[0].size(); ++i) CHECK(shots[0][i] == shots[1][i]);
    CHECK(shots[0][3] != shots[0][3 + scenes.size()]);      // with that texture and without it
    CHECK(shots[0][2] != shots[0][2 * scenes.size()]);      // with the sheet and without it
    vkDestroySampler(r.dev->device(), sampler, nullptr);
}

// The reader has no room for new meshes as long as old ones are held here, whatever is drawn in between.
NXTEST(particles_meshes_are_given_back) {
    Rig r;
    REQUIRE(r.make());
    World w(r);
    REQUIRE(w.ok);
    const own::Effects e = even_sky();
    const auto shape = [](float half) {
        Effect f(0, 2, -5, 4);
        f.color(1, 0, 0);
        f.mesh = std::make_shared<own::ParticleMesh>();
        f.mesh->radius = 2 * half;
        for (const auto& [x, y] : {std::pair{-half, -half}, {half, -half}, {half, half}, {-half, -half}, {half, half}, {-half, half}})
            f.mesh->triangles.push_back({{x, y, 0}, {0, 0, 1}, {0, 0}, {255, 255, 255, 255}});
        return f;
    };
    const auto red = [&](const Effect& f) {
        const std::vector<uint8_t> px = w.show(with(e, {f}), 10, 2);
        return !px.empty() && at(px, 64, 48)[0] > 150 && at(px, 64, 48)[1] < 60;
    };
    const Effect stays = shape(0.4f);
    std::weak_ptr<own::ParticleMesh> held;
    {
        const Effect f = shape(0.5f);
        held = f.mesh;
        CHECK(red(f));
    }
    CHECK(red(stays));
    CHECK(!held.expired());                                 // it could soon be wanted again
    for (int i = 0; i < 130 && !held.expired(); ++i) REQUIRE(!w.show(e, 10, 2).empty());   // five frames each, without any effect
    CHECK(held.expired());
    CHECK(red(stays) && red(shape(0.5f)));
    // One that is larger than all the room there is: it is left out and counted, and the others stay.
    const Effect large = shape(0.5f);
    large.mesh->triangles.resize((size_t{64} << 20) / sizeof(own::ParticleMesh::Vertex) + 3);
    CHECK(!red(large) && w.own.stats().dropped >= 1);
    CHECK(red(stays) && w.own.stats().dropped == 0);
}
