// SPDX-License-Identifier: GPL-3.0-or-later
// Synthetic slot registry, body and stand-in. No graphics device is needed.
#include "ObeliskChamber_own_self.h"
#include "test_framework.h"

NXTEST_GROUP(gfx_own_self_read)

using namespace nxrt;
using namespace nxrt::games::ObeliskChamber::own_read;

namespace {
template<size_t Size> struct Block {
    alignas(16) uint8_t bytes[Size] = {};
    Addr at() const { return reinterpret_cast<Addr>(bytes); }
    template<class T> void put(unsigned pos, T v) { std::memcpy(bytes + pos, &v, sizeof v); }
};

struct Figure {
    Block<624> model;
    Block<224> shapes;
    Block<96> proxy;
    Block<24> renderer;
    Block<416> material;
    Addr flags[2] = {4, 0x8004}, renderers[2] = {};
    uint32_t shown = 1;

    Figure() {
        model.put(144, &shown);
        model.put(152, &shown);
        model.put(164, uint16_t{2});
        model.put(176, shapes.at());
        model.put(576, renderers);
        model.put(616, flags);
        renderers[0] = renderers[1] = renderer.at();
        renderer.put(16, material.at());
        material.put(312, Addr{32});
        shapes.put(112, proxy.at());
        proxy.put(91, uint8_t{1});
    }
};

struct Registry {
    Figure body, inactive;
    Block<64> module, entry;
    Block<320> slots;
    Block<48> models;
    Addr predecessor = entry.at(), bucket = reinterpret_cast<Addr>(&predecessor);

    Registry() {
        module.put(8, slots.at());
        module.put(16, slots.at() + sizeof slots.bytes);
        module.put(32, &bucket);
        module.put(40, Addr{1});
        module.put(56, Addr{1});
        slots.put(160, uint8_t{1});
        slots.put(164, uint32_t{1});
        slots.put(280, Addr{73});
        slots.put(288, uint8_t{1});
        entry.put(8, Addr{73});
        entry.put(16, Addr{73});
        entry.put(32, models.at());
        entry.put(40, models.at() + sizeof models.bytes);
        models.put(0, body.model.at());
        models.put(24, inactive.model.at());
    }
};
}  // namespace

NXTEST(hidden_head) {
    Registry r;
    SelfShadows self;
    own::Characters out;
    self.read(r.module.at(), out);
    REQUIRE(self.items.size() == 2);
    own::CharacterMesh visible;
    self.tag({r.body.model.at(), r.body.renderer.at(), 0, 0}, visible, out, true);
    // Slot zero was unused. Do not close the gap or include a stand-in
    // from an inactive model that has no visible sibling.
    CHECK_EQ(visible.person, 2u);
    CHECK_EQ(visible.receiver, 2u);
    self.hidden(out, [&](Reader&, const BendingMesh& b) {
        CHECK_EQ(b.model, r.body.model.at());
        CHECK_EQ(b.index, 1);
        out.meshes.emplace_back();
        return true;
    });
    REQUIRE(out.meshes.size() == 1);
    CHECK(out.meshes[0].fine_only);
    CHECK_EQ(out.meshes[0].person, 2u);
    CHECK_EQ(out.meshes[0].receiver, 0u);
    CHECK_EQ(out.fine_shapes, 1u);
    CHECK_EQ(out.invalid, 0u);

    // On the next frame neither model is visible. No proxy survives.
    self.read(r.module.at(), out);
    self.hidden(out, [](Reader&, const BendingMesh&) { CHECK(false); return false; });
    CHECK_EQ(out.invalid, 0u);
}

// A see-through sheet over the skin has both switches on, and still throws no shade on what is right under it. It gets shade like the rest.
NXTEST(see_through_casts_nothing) {
    for (const uint32_t blend : {0u, 1u, 2u, 3u, 4u}) {     // solid, two ways to be see-through, added, multiplied
        Registry r;
        r.body.material.put(400, blend);
        SelfShadows self;
        own::Characters out;
        self.read(r.module.at(), out);
        own::CharacterMesh mesh;
        self.tag({r.body.model.at(), r.body.renderer.at(), 0, 0}, mesh, out, true);
        const bool casts = blend == 0 || blend == 4;
        CHECK_EQ(mesh.person, casts ? 2u : 0u);
        CHECK_EQ(mesh.receiver, 2u);
        int hidden = 0;
        self.hidden(out, [&](Reader&, const BendingMesh&) { return ++hidden, out.meshes.emplace_back(), true; });
        CHECK_EQ(hidden, casts ? 1 : 0);
        CHECK_EQ(out.invalid, 0u);
    }
}

NXTEST(independent_switches) {
    Registry r;
    SelfShadows self;
    own::Characters out;
    self.read(r.module.at(), out);
    own::CharacterMesh mesh;
    const BendingMesh source{r.body.model.at(), r.body.renderer.at(), 0, 0};
    self.tag(source, mesh, out, false);
    CHECK_EQ(mesh.person, 2u);
    CHECK_EQ(mesh.receiver, 0u);
    r.body.flags[0] = 0;
    self.tag(source, mesh, out, true);
    CHECK_EQ(mesh.person, 0u);
    CHECK_EQ(mesh.receiver, 2u);
    r.body.shown = 0;
    self.hidden(out, [](Reader&, const BendingMesh&) { CHECK(false); return false; });
    CHECK_EQ(out.invalid, 0u);

    r.slots.put(164, uint32_t{16});
    self.read(r.module.at(), out);
    CHECK(self.items.empty());
    CHECK_EQ(out.invalid, 1u);
}
