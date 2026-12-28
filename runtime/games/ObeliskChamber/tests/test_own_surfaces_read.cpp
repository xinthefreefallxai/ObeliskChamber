// SPDX-License-Identifier: GPL-3.0-or-later
// The settings of a made-up view, with local overrides, inherited settings and a change of place.
#include <limits>

#include "ObeliskChamber_own_surfaces.h"
#include "test_framework.h"
NXTEST_GROUP(gfx_own_surfaces_read)

using namespace nxrt;
using namespace nxrt::games::ObeliskChamber::own_read;

namespace {
struct Object {
    alignas(16) uint8_t data[1024] = {};
    Addr address() const { return reinterpret_cast<Addr>(data); }
    template<typename T> void put(unsigned at, T v) { std::memcpy(data + at, &v, sizeof v); }
};
}  // namespace

NXTEST(switches_and_inheritance) {
    struct Reset {
        decltype(snapshot_span) saved = snapshot_span;
        ~Reset() { snapshot_span = saved; }
    } reset;
    snapshot_span = [](Addr a, uint64_t) { return a > 4096; };
    Object task, input, arg, frame, groups, ao, cs;
    task.put(56, input.address());
    task.put(64, input.address() + 24);
    task.put(80, arg.address());
    input.put(0, frame.address());
    frame.put(40, frame.address());
    arg.put(0, frame.address());
    frame.put(8, groups.address());
    groups.put(56, ao.address());
    groups.put(40, cs.address());
    ao.put(0, kMain + 0x1fff3b8);
    ao.put(128, 0.4f);
    ao.put(172, 0.3f);
    ao.put(176, uint8_t{1});
    ao.put(280, uint8_t{1});
    ao.put(360, 0.5f);
    ao.put(440, 0.03f);
    ao.put(520, 2.0f);
    ao.put(600, 0.7f);
    cs.put(0, kMain + 0x1fffb38);
    cs.put(89, uint8_t{1});
    cs.put(200, 0.35f);
    cs.put(280, 11u);
    cs.put(360, 0.25f);
    cs.put(440, 0.00001f);
    cs.put(520, 0.75f);
    cs.put(680, 12.0f);
    cs.put(760, 1.0f);
    cs.put(832, uint8_t{1});
    cs.put(912, 70.0f);
    own::SurfaceSettings s;
    Addr kind = 0;
    surfaces::Previous owner;
    const auto read = [&] { return surfaces::read(task.address(), input.address(), s, kind, owner); };
    using surfaces::Failure;
    REQUIRE(read() == Failure::None);
    CHECK_EQ(s.corners.radius, 0.5f);
    CHECK_EQ(s.corners.strength, 0.7f);
    CHECK_EQ(s.corners.direct, 0.4f);
    CHECK_EQ(s.corners.tint, 0.3f);
    CHECK_EQ(s.contact.steps, 0u);
    cs.put(90, uint8_t{1});
    REQUIRE(read() == Failure::None);
    CHECK_EQ(s.contact.steps, 11u);
    CHECK_EQ(s.contact.thickness, 0.0025f);
    CHECK_EQ(s.contact.min_angle, 70.0f);
    CHECK(s.contact.exclude_grass);
    {
        using namespace nxrt::games::ObeliskChamber;
        const Own* old = g_build.own;
        g_build.own = own_table("BDE67CF40E0FE77113188F3AA9D01DD545C6B536", kMain);
        CHECK(read() == Failure::Corners);
        ao.put(0, kMain + 0x203e758);
        CHECK(read() == Failure::Contact);
        cs.put(0, kMain + 0x203eed8);
        CHECK(read() == Failure::None);
        CHECK_EQ(s.contact.steps, 11u);
        CHECK_EQ(s.corners.direct, 0.4f);
        CHECK_EQ(s.corners.tint, 0.3f);
        g_build.own = old;
        ao.put(0, kMain + 0x1fff3b8);
        cs.put(0, kMain + 0x1fffb38);
    }
    uint32_t shot = 7;
    const auto update = [&](bool cut) { own_read_surfaces(task.address(), input.address(), s, shot += cut); };
    update(true);
    cs.put(280, ~0u);
    update(false);
    CHECK_EQ(s.contact.steps, 11u);     // hold once through a transient failure
    update(false);
    CHECK_EQ(s.contact.steps, 0u);
    cs.put(280, 11u);
    update(false);
    cs.put(280, ~0u);
    frame.put(40, arg.address());
    update(false);
    CHECK_EQ(s.contact.steps, 0u);      // different view
    frame.put(40, frame.address());
    update(true);
    CHECK_EQ(s.contact.steps, 0u);      // cut
    CHECK(read() == Failure::Contact);
    CHECK_EQ(s.contact.steps, 0u);
    CHECK_EQ(s.corners.strength, 0.7f);
    cs.put(280, 11u);
    ao.put(568, uint8_t{1});
    REQUIRE(read() == Failure::None);
    CHECK_EQ(s.corners.strength, 0.0f);
    CHECK_EQ(s.corners.direct, 0.4f);
    CHECK_EQ(s.contact.steps, 11u);      // contact shadows are independent of the corner strength
    ao.put(564, std::numeric_limits<float>::quiet_NaN());
    // Even an unreadable screen strength is irrelevant with the player switch off.
    REQUIRE(surfaces::read(task.address(), input.address(), s, kind, owner, false) == Failure::None);
    CHECK_EQ(s.corners.strength, 0.0f);
    CHECK_EQ(s.corners.direct, 0.4f);
    CHECK_EQ(s.corners.tint, 0.3f);
    CHECK_EQ(s.contact.steps, 11u);
    CHECK(read() == Failure::Corners);
    CHECK_EQ(s.corners.strength, 0.0f);
    ao.put(250, uint8_t{1});             // disabled: no strength read
    CHECK(read() == Failure::None);
    CHECK_EQ(s.contact.steps, 11u);
    ao.put(0, kMain + 0x10);
    CHECK(read() == Failure::Corners);
    CHECK_EQ(kind, kMain + 0x10);
    task.put(56, Addr{0});
    CHECK(read() == Failure::View);
}

NXTEST(overhead_settings) {
    struct Reset {
        decltype(snapshot_span) saved = snapshot_span;
        ~Reset() { snapshot_span = saved; }
    } reset;
    snapshot_span = [](Addr a, uint64_t) { return a > 4096; };
    Object task, arg, frame, groups, settings, inputs, root, scene, field, texture;
    own::SurfaceSettings::Baked b;
    const auto read = [&]() { return surfaces::baked(task.address(), inputs.address(), b); };
    task.put(80, arg.address());
    arg.put(0, frame.address());
    frame.put(8, groups.address());
    groups.put(72, settings.address());
    inputs.put(96, root.address());
    root.put(8, scene.address());
    CHECK(read() && !b.texture);
    scene.put(248, field.address());
    settings.put(0, kMain + 0x1fff3f8);
    settings.put(128, 0.3f);
    settings.put(288, 3.0f);
    settings.put(368, 0.2f);
    field.put(0, texture.address());
    field.put(8, 123u);
    texture.put(0, texture.address());
    texture.put(8, nvn::be::kGuestMagic);
    texture.put(12, static_cast<uint32_t>(nvn::be::Texture::kKind));
    field.put(32, 0.125f);
    field.put(36, 0.25f);
    field.put(48, 4.0f);
    field.put(52, 5.0f);
    field.put(76, uint8_t{1});
    field.put(77, uint8_t{1});
    field.put(80, 4.0f);
    field.put(84, 2.0f);
    REQUIRE(read());
    CHECK(b.texture && b.power == 3 && b.minimum == 0.2f);
    CHECK(b.rate[0] == 4 && b.rate[1] == 2);
    CHECK(b.threshold[0] == -1 && b.threshold[1] == 0.5f);
    field.put(80, 0.0f);
    CHECK(!read() && !b.texture);
    field.put(76, uint8_t{0});
    REQUIRE(read());
    CHECK(b.rate[1] == 5);

    Object ao, cs;
    task.put(56, inputs.address());
    task.put(64, inputs.address() + 24);
    inputs.put(0, frame.address());
    frame.put(40, frame.address());
    groups.put(56, ao.address());
    groups.put(40, cs.address());
    ao.put(0, kMain + 0x1fff3b8);
    cs.put(0, kMain + 0x1fffb38);
    cs.put(760, 1.0f);
    own::SurfaceSettings out;
    uint32_t shot = 7;
    const auto previous = [&](bool cut = false) {
        own_read_surfaces(task.address(), inputs.address(), out, shot += cut);
        return out.baked.texture;
    };
    REQUIRE(previous(true) == b.texture);
    texture.put(8, 0u);
    CHECK(previous() == b.texture);
    CHECK(!previous());
    texture.put(8, nvn::be::kGuestMagic);
    REQUIRE(previous() == b.texture);
    scene.put(248, Addr{0});
    CHECK(read() && !b.texture && b.power == 0);
    CHECK(!previous());   // an absent field is a successful read
    scene.put(248, field.address());
    texture.put(8, 0u);
    CHECK(!read() && !b.texture);
}

NXTEST(spot_projection) {
    struct Reset {
        decltype(snapshot_span) saved = snapshot_span;
        ~Reset() { snapshot_span = saved; }
    } reset;
    snapshot_span = [](Addr a, uint64_t) { return a > 4096; };
    Object callback, box, texture;
    using surfaces::SpotResult;
    own::DarkSpot s;
    const auto read = [&]() {
        Reader r;
        return surfaces::spot(r, callback.address(), s);
    };
    callback.put(0, kMain + 0x1ffe940);
    callback.put(8, box.address());
    box.put(0, kMain + 0x1ffe858);
    box.put(248, texture.address());
    box.put(256, 301u);
    CHECK(read() == SpotResult::Waiting);
    box.put(264, uint8_t{1});
    box.put(424, 2u);
    CHECK(read() == SpotResult::Unknown);
    box.put(424, 0u);
    box.put(416, 1.0f);
    texture.put(0, texture.address());
    texture.put(8, nvn::be::kGuestMagic);
    texture.put(12, static_cast<uint32_t>(nvn::be::Texture::kKind));
    box.put(408, 7u);
    CHECK(read() == SpotResult::Unknown);  // singular box
    box.put(176, -2.0f);
    box.put(196, 0.5f);
    box.put(216, 4.0f);
    box.put(224, 6.0f);
    box.put(228, 7.0f);
    box.put(232, 8.0f);
    box.put(408, 0u);
    CHECK(read() == SpotResult::Unknown);  // valid box but no sampler
    box.put(408, 7u);
    REQUIRE(read() == SpotResult::Ready);
    CHECK_EQ(static_cast<uint32_t>(s.picture), static_cast<uint32_t>(nvn::be::make_texture_handle(301u, 7u)));
    CHECK(s.mirrored);
    CHECK(s.to_box[0] == -0.5f && s.to_box[5] == 2 && s.to_box[10] == 0.25f);
    CHECK(s.to_box[3] == 3 && s.to_box[7] == -14 && s.to_box[11] == -2);
    // Cross the axis-aligned bounds. The projection stays the same.
    box.put(424, 1u);
    box.put(272, 0.75f);
    REQUIRE(read() == SpotResult::Ready);
    CHECK(s.uv[0] == 0.75f);
    box.put(176, 2.0f);   // the address was recycled
    REQUIRE(read() == SpotResult::Ready);
    CHECK(!s.mirrored && s.to_box[3] == -3);
    box.put(272, std::numeric_limits<float>::quiet_NaN());
    CHECK(read() == SpotResult::Unknown);
}

NXTEST(water_settings) {
    using namespace nxrt::games::ObeliskChamber;
    struct Reset {
        const Own* build = g_build.own;
        decltype(snapshot_span) saved = snapshot_span;
        ~Reset() { snapshot_span = saved; g_build.own = build; }
    } reset;
    snapshot_span = [](Addr a, uint64_t) { return a > 4096; };
    Object task, arg, frame, groups, inputs;
    task.put(56, inputs.address());
    task.put(64, inputs.address() + 24);
    inputs.put(0, frame.address());
    frame.put(40, frame.address());
    const auto older = own_table("DB93B0125F4850601D61C3EDDE012F8EB2ECFE77", kMain);
    const auto newer = own_table("BDE67CF40E0FE77113188F3AA9D01DD545C6B536", kMain);
    REQUIRE(older && newer);
    CHECK_EQ(older->kWaterReflection, 0x1fffa38u);
    CHECK_EQ(newer->kWaterReflection, 0x203edd8u);
    g_build.own = newer;
    alignas(16) uint8_t data[1440]{};
    task.put(80, arg.address());
    arg.put(0, frame.address());
    frame.put(8, groups.address());
    groups.put(48, reinterpret_cast<Addr>(data));
    const auto put = [&](unsigned offset, auto value) { std::memcpy(data + offset, &value, sizeof value); };
    put(0, kMain + newer->kWaterReflection);
    own::WaterReflection w;
    const auto read = [&]() { return surfaces::water(task.address(), inputs.address(), w); };
    const uint64_t reflection = string_hash({6, 'S', 'S', 'R'});
    const auto layers = [&](bool mirror) {
        own::Scene scene;
        scene.surfaces.reflection = w;
        for (uint64_t name : std::array<uint64_t, 2>{0x9fc3568ec8629bda, reflection})
            if (auto* layer = surfaces::clear_layer(name, scene)) layer->emplace_back();
        CHECK_EQ(scene.clear_draws.size(), 1u);
        CHECK_EQ(scene.water_draws.size(), mirror ? 1u : 0u);
        scene.surfaces = {};   // reading the rest of the surface settings replaces the group
        surfaces::keep_water(scene, w);
        CHECK(scene.surfaces.reflection.enabled() == mirror);
        scene.water_draws.clear();
        surfaces::keep_water(scene, w);
        CHECK(!scene.surfaces.reflection.enabled());
    };
    CHECK(read());
    CHECK(!w.enabled());
    CHECK(!surfaces::water_layer(reflection, w));
    layers(false);
    put(120, uint8_t{1});
    put(200, 2u);
    put(280, 0.5f);
    put(360, 120.0f);
    put(440, 32u);
    put(520, 0.03f);
    put(680, 2.0f);
    put(832, 8u);
    put(904, uint8_t{1});
    put(1048, uint8_t{1});
    put(1120, uint8_t{1});
    put(1200, 1.0f);
    put(1280, 0.3f);
    put(1360, 0.002f);
    REQUIRE(read());
    CHECK(surfaces::water_layer(reflection, w));
    layers(true);
    g_build.own = older;
    REQUIRE(read());
    layers(false);
    g_build.own = newer;
    REQUIRE(read());
    CHECK(!surfaces::water_layer(string_hash({10, 'W', 'a', 't', 'e', 'r'}), w));
    CHECK_EQ(w.resolution, 2u);
    CHECK_EQ(w.trace, 32u);
    REQUIRE(surfaces::water(task.address(), inputs.address(), w, surfaces::water_limit("Reduced")));
    CHECK_EQ(w.trace, 8u);
    put(440, 6u);
    REQUIRE(surfaces::water(task.address(), inputs.address(), w, surfaces::water_limit("low")));
    CHECK_EQ(w.trace, 6u);
    REQUIRE(surfaces::water(0, 0, w, surfaces::water_limit("off")));    // off needs no graph
    CHECK(!w.enabled());
    layers(false);
    CHECK_EQ(surfaces::water_limit("0"), 0u);
    put(440, 32u);
    REQUIRE(surfaces::water(task.address(), inputs.address(), w, surfaces::water_limit("full")));
    CHECK_EQ(w.trace, 32u);
    CHECK_EQ(w.refine, 8u);
    CHECK(w.fill && w.unseen && w.advanced && !w.jitter);
    CHECK(w.length == 120 && w.bias == 0.03f && w.power == 2 && w.intensity == 1);
    CHECK(w.history == 0.3f && w.speed == 0.002f);
    put(168, uint8_t{1});
    put(164, 3u);
    put(408, uint8_t{1});
    put(404, 16u);
    REQUIRE(read());
    CHECK_EQ(w.trace, 16u);
    CHECK_EQ(w.resolution, 3u);
    put(168, uint8_t{0});
    put(408, uint8_t{0});
    REQUIRE(read());
    CHECK_EQ(w.resolution, 2u);
    CHECK(w.enabled());
    put(248, uint8_t{1});
    put(244, 0.8f);
    REQUIRE(read());
    CHECK(w.enabled());    // water ignores the gloss cutoff
    uint32_t shot = 7;
    const auto view = [&](bool cut = false) {
        surfaces::read_water(task.address(), inputs.address(), w, 128, shot += cut);
        return w.enabled();
    };
    REQUIRE(view(true));
    put(440, ~0u);
    CHECK(view());
    CHECK(!view());
    put(440, 32u);
    REQUIRE(view());
    put(440, ~0u);
    CHECK(!view(true));
    put(440, 32u);
    REQUIRE(view());
    put(440, ~0u);
    frame.put(40, task.address());
    CHECK(!view());
    frame.put(40, frame.address());
    put(440, 32u);
    REQUIRE(view());
    Object other;
    other.put(48, reinterpret_cast<Addr>(data));
    frame.put(8, other.address());
    put(440, ~0u);
    CHECK(!view());    // same camera, different settings group
    frame.put(8, groups.address());
    put(440, 32u);
    REQUIRE(view());
    put(0, kMain + older->kWaterReflection);
    CHECK(!view());    // same group, unexpected type
    put(0, kMain + newer->kWaterReflection);
    put(440, ~0u);
    CHECK(!read());
    CHECK(!w.enabled());
    put(90, uint8_t{1});
    CHECK(read());   // disabled locally, no ray count read
    CHECK(!w.enabled());

    // What was refused, by name.
    put(90, uint8_t{0});
    surfaces::Refused why;
    const auto refused = [&]() { return !surfaces::water(task.address(), inputs.address(), w, 128, &why) && !w.enabled(); };
    CHECK(refused());
    CHECK(std::string(why.what) == "steps");
    CHECK(why.value == double(~0u) && why.type == kMain + newer->kWaterReflection);
    put(440, 32u);
    for (const auto& [at, name] : {std::pair{360u, "length"}, {520u, "bias"}, {600u, "normal weight"}, {680u, "distance power"}, {1200u, "intensity"},
                                  {1280u, "kept share"}, {1360u, "rejection speed"}}) {
        float good;
        std::memcpy(&good, data + at, sizeof good);
        for (float bad : {-1.0f, 1e6f, std::numeric_limits<float>::quiet_NaN()}) {
            put(at, bad);
            CHECK(refused());
            CHECK(std::string(why.what) == name);
        }
        put(at, good);
        CHECK(read());
    }
    put(0, kMain);
    CHECK(refused());
    CHECK(std::string(why.what) == "the type");
    put(0, kMain + older->kWaterReflection);
    CHECK(refused());
    g_build.own = older;
    CHECK(read() && !w.enabled());
    g_build.own = newer;
    put(0, kMain + newer->kWaterReflection);
    REQUIRE(read() && w.enabled());
    frame.put(40, Addr{0});
    CHECK(refused());
    frame.put(40, frame.address());
    task.put(56, frame.address());
    CHECK(refused());
    task.put(56, inputs.address());
    CHECK(read() && w.enabled());
}
