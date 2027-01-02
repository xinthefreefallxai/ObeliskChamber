// SPDX-License-Identifier: GPL-3.0-or-later
// Which render graphs may have our picture, and which can do without the game's scene (ObeliskChamber_own_graph.h): made-up graphs, as other places of
// the game may have them.

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <cstdlib>
#include <deque>
#include <memory>
#include <vector>

#include "ObeliskChamber_build.h"
#include "ObeliskChamber_game.h"
#include "nxrt/hooks.h"
#include "nxrt/log.h"
#include "nxrt/mod_notice.h"
#include "ObeliskChamber_presets.h"
#include "ObeliskChamber_own_graph.h"
#include "ObeliskChamber_own_reader.h"
#include "ObeliskChamber_own_sight.h"
#include "nvn_own.h"
#include "nxrt/abi.h"
#include "nxrt/config.h"
#include "nxrt/game.h"
#include "nxrt/own_reading.h"
#include "nxrt/own_takeover.h"
#include "gfx/out_of_memory.h"
#include "own_test_memory.h"
#include "test_platform.h"
NXTEST_GROUP(gfx_own_graph)

using namespace nxrt;
using namespace nxrt::games::ObeliskChamber;
using own_graph::Plan;
using own_read::kMain;
using Why = own_graph::Plan::Why;

NXTEST(scene_options_follow_the_running_renderer_during_comparison_and_retry) {
    config_clear();
    config_set("fefw", "reflections", "off");
    config_set("gfx", "own_renderer", "true");
    const auto check_game = [] {
        CHECK(scene_setting_reason("own_glow_width"));
        CHECK(!scene_setting_reason("reflections"));
        CHECK(!scene_setting_reason("shading_rate"));
        CHECK(graphics_preset_current() == -1);
    };
    check_game();   // saved for the next start
    own::configure();
    config_set("gfx", "own_renderer", "false");    // Game is pending
    CHECK(!scene_setting_reason("own_glow_width"));
    CHECK(scene_setting_reason("reflections"));
    CHECK(!scene_setting_reason("shading_rate"));
    CHECK(!scene_setting_reason("ambient_occlusion"));
    CHECK(graphics_preset_current() == 2);   // Medium, with the inactive key ignored
    const auto* old = g_build.own;
    g_build.own = own_table("BDE67CF40E0FE77113188F3AA9D01DD545C6B536", kMain);
    CHECK(!scene_setting_reason("reflections"));
    CHECK(graphics_preset_current() == -1);
    CHECK(option_reset("fefw", "reflections") == OptionReset::Apply);
    g_build.own = own_table("DB93B0125F4850601D61C3EDDE012F8EB2ECFE77", kMain);
    CHECK(scene_setting_reason("reflections"));
    CHECK(graphics_preset_current() == 2);
    g_build.own = old;
    config_set("gfx", "own_glow_width", "PiCtUrE");
    apply_glow();
    CHECK(own::glow_as_drawn());
    config_set("gfx", "own_glow_width", "console");
    apply_glow();
    CHECK(!own::glow_as_drawn());
    own::cycle_view();
    CHECK(!scene_setting_reason("own_glow_width"));
    CHECK(scene_setting_reason("reflections"));
    CHECK(!scene_setting_reason("shading_rate"));
    CHECK(scene_view_note() && std::strstr(scene_view_note(), "comparison"));
    CHECK(graphics_preset_current() == 2);
    own::set_view(own::View::Own);
    CHECK(!scene_view_note());
    own::report_start_problem(own::StartProblem::Memory);
    check_game();
    CHECK(scene_setting_reason("own_glow_width") && std::strstr(scene_setting_reason("own_glow_width"), "retry"));
    own::report_start_problem(own::StartProblem::None);
    CHECK(!scene_setting_reason("own_glow_width"));
    own::cannot_start(true);
    check_game();
    CHECK(config_get_str("fefw", "reflections", "") == "off");
    config_clear();
    own::configure();
    modnotice::reset_for_tests();
}

NXTEST(restore_defaults_saves_inactive_rows_without_applying_them) {
    config_clear();
    own::configure();
    CHECK(option_reset("gfx", "own_glow_width") == OptionReset::SaveOnly);
    CHECK(option_reset("fefw", "reflections") == OptionReset::Apply);
    config_set("gfx", "own_renderer", "on");
    own::configure();
    CHECK(option_reset("gfx", "own_glow_width") == OptionReset::Apply);
    CHECK(option_reset("fefw", "reflections") == OptionReset::SaveOnly);
    CHECK(option_reset("nvn", "shading_rate") == OptionReset::Apply);
    const char* key = "NXRT_FEFW_REFLECTIONS";
    const std::string previous = std::getenv(key) ? std::getenv(key) : "";
    nxtest::set_env(key, "off");
    CHECK(option_reset("fefw", "reflections") == OptionReset::SaveOnly);
    config_set("gfx", "own_renderer", "off");
    own::configure();
    CHECK(option_reset("fefw", "reflections") == OptionReset::SaveOnly);
    nxtest::set_env(key, previous.c_str());
    for (const char* name : {"own_renderer", "own_glow_width"}) {
        const auto env = config_env_name("gfx", name);
        const std::string old = std::getenv(env.c_str()) ? std::getenv(env.c_str()) : "";
        nxtest::set_env(env.c_str(), "1");
        CHECK(option_reset("gfx", name) == OptionReset::SaveOnly);
        nxtest::set_env(env.c_str(), old.c_str());
    }
    config_clear();
    own::configure();
}

NXTEST(restore_glow_while_native_waits_for_memory) {
    config_clear();
    config_set("gfx", "own_renderer", "on");
    config_set("gfx", "own_glow_width", "picture");
    own::configure();
    own::report_start_problem(own::StartProblem::Memory);
    CHECK(own::glow_as_drawn());
    CHECK(option_reset("gfx", "own_glow_width") == OptionReset::SaveOnly);
    CHECK(save_option_default("gfx", "own_glow_width", "console", [](const char* section, const char* key, const char* value) {
        config_set(section, key, value);
        return true;
    }));
    own::report_start_problem(own::StartProblem::None);
    CHECK(!own::glow_as_drawn());
    config_clear();
    own::configure();
    modnotice::reset_for_tests();
}

NXTEST(scene_choice_waits_for_restart_and_reports_missing_game_support) {
    config_clear();
    own::configure();
    CHECK(!own::enabled() && !own::only() && !own::start_problem());
    own::report_start_problem(own::StartProblem::Hooks);
    CHECK(!own::enabled() && own::start_problem());
    own::cannot_start(false);
    CHECK(own::start_problem() && std::strstr(own::start_problem(), "hooks"));
    own::configure();
    own::cannot_start(true, own::StartProblem::Version);
    CHECK(!own::enabled() && own::start_problem());
    CHECK(scene_setting_reason("own_glow_width") == own::start_problem());
    config_set("gfx", "own_renderer", "true");
    CHECK(!own::enabled());
    own::configure();
    CHECK(own::wanted() && own::only() && !own::glow_as_drawn());
    CHECK(!config_has("gfx", "own_renderer_uncalled"));
    config_set("gfx", "own_glow_width", "Picture");
    config_set("gfx", "own_renderer_only", "false");
    own::configure();
    CHECK(own::wanted() && !own::only());
    CHECK(own::glow_as_drawn());
    modnotice::reset_for_tests();
    own::configure();
    own_scene_check();   // no lifted depth function in a test
    CHECK(!own::wanted() && own::start_problem());
    CHECK(modnotice::stats_for_tests().posted == 1);
    modnotice::reset_for_tests();
    config_clear();
    own::configure();
    CHECK(!own::enabled() && !own::start_problem());
}

namespace {
constexpr uint32_t kClears = 0xbae750, kShadow = 0xbc99d0, kDepth = 0xbaf410, kSurfaces = 0xbaf9c0, kLight = 0xbc92e0, kExposure = 0xbbac80, kShapes = 0xb9f550;
constexpr uint32_t kEffects2D = 0xba9b00, kDepthCopy = 0xbc4280, kMenus = 0xbda1d0, kCurve = 0xbd4980, kSharp = 0xbd4f00;
constexpr uint32_t kCapture = 0xbd73d0, kEnd = 0xbd5450, kFence = 0xb5ecb0, kReflections = 0xbb1270, kBlur = 0xbc08a0, kNobodyKnows = 0xb12340;
constexpr int kOutside = 40;                 // from here on: things that are not the graph's own, so its table does not have them

uint64_t addr(const void* p) { return reinterpret_cast<uint64_t>(p); }
uint64_t g_cut = 0;                          // an address that cannot be read

// Where the code of the passes would be. Only the two instructions that say where things lie in the node are looked at.
bool code_there() {
    static const bool ok = nxtest::guest_pages(kMain + 0xb00000, 0xf0000) != nullptr;
    return ok;
}

struct Made {
    struct Pass {
        uint32_t code;
        std::vector<int> uses;               // in its lists, and it has a pointer to each
        bool on = true;
        bool closure = true;                 // its code begins as we know it
        std::vector<int> behind = {};        // pointers past its own end
        std::vector<int> listed = {};        // in its lists only
        std::vector<int> given = {};         // pointers only, the last ones of its inputs
        uint32_t end = 0xd8;                 // where its closure's pointer lies
        std::vector<int> left = {};          // pointers behind its outputs, right before its closure
        uint32_t outputs = 0xb0;             // where they begin
    };
    struct alignas(8) Node { uint8_t bytes[own_graph::kFarthest + 64] = {}; };
    struct Row { uint64_t at; int32_t first, last; };
    std::vector<Pass> passes;
    std::deque<std::array<uint64_t, 4>> types;
    std::deque<Node> nodes;
    std::deque<std::vector<uint64_t>> lists;
    std::vector<uint64_t> list;
    std::array<std::array<uint64_t, 2>, 64> things = {};   // the resources: only their addresses count
    std::vector<Row> rows;
    alignas(8) uint8_t graph[96] = {};
    std::unique_ptr<own_graph::Look> look = std::make_unique<own_graph::Look>();

    explicit Made(std::vector<Pass> of, std::vector<Row> given = {}) : passes(std::move(of)) {
        std::array<bool, 64> made = {};
        for (const Pass& p : passes) {
            uint8_t* n = nodes.emplace_back().bytes;
            types.push_back({0, 0, 0, kMain + p.code});
            const auto put = [&](uint64_t at, uint64_t v) { std::memcpy(n + at, &v, sizeof v); };
            put(0, addr(&types.back()));
            n[84] = p.on;
            std::vector<uint64_t> makes, uses;
            const auto list_it = [&](int t) { (std::exchange(made[t], true) ? uses : makes).push_back(addr(&things[t])); };
            uint64_t at = own_graph::kFirstInput;
            for (const int u : p.uses) { put(at, addr(&things[u])); at += 8; list_it(u); }
            for (const int u : p.listed) list_it(u);
            at = p.outputs - 8 * p.given.size();
            for (const int u : p.given) { put(at, addr(&things[u])); at += 8; }
            at = p.end - own_graph::kClosure - 8 * p.left.size();
            for (const int u : p.left) { put(at, addr(&things[u])); at += 8; }
            put(p.end, addr(n) + p.end - own_graph::kClosure);
            at = p.end + 8;
            for (const int u : p.behind) { put(at, addr(&things[u])); at += 8; }
            for (auto [where, what] : {std::pair{own_graph::kMakes, &makes}, std::pair{own_graph::kUses, &uses}}) {
                const auto& l = lists.emplace_back(std::move(*what));
                put(where, l.empty() ? 0 : addr(l.data()));
                put(where + 8, l.empty() ? 0 : addr(l.data() + l.size()));
            }
            list.push_back(addr(n));
        }
        // As the game counts them: from the first pass that lists a thing to the last one
        for (int t = 0; t < kOutside; ++t) {
            int first = -1, last = -1;
            for (int i = 0; i < static_cast<int>(passes.size()); ++i)
                for (const auto* u : {&passes[i].uses, &passes[i].listed})
                    if (std::find(u->begin(), u->end(), t) != u->end()) { if (first < 0) first = i; last = i; }
            const bool set = std::any_of(given.begin(), given.end(), [&](const Row& r) { return r.at == static_cast<uint64_t>(t); });
            if (first >= 0 && !set) rows.push_back({addr(&things[t]), first, last});
        }
        for (Row r : given) { r.at = addr(&things[r.at]); rows.push_back(r); }
        const uint64_t head[] = {addr(list.data()), addr(list.data() + list.size()), addr(rows.data()), addr(rows.data() + rows.size())};
        std::memcpy(graph + 48, head, 16);
        std::memcpy(graph + 72, head + 2, 16);
    }
    template<class F> auto with_memory(F f) const {
        code_there();
        for (const Pass& p : passes) {
            const uint32_t load = p.closure ? 0xf9400000u | p.end / 8 << 10 : 0xd503201f, add = 0x9100000a | p.outputs << 10;
            if (p.code - 0xb00000 < 0xf0000) std::memcpy(reinterpret_cast<void*>(kMain + p.code + own_graph::kLoadsClosure), &load, sizeof load),
                                                    std::memcpy(reinterpret_cast<void*>(kMain + p.code + own_graph::kFindsOutputs), &add, sizeof add);
        }
        own_read::snapshot_span = [](own_read::Addr at, uint64_t bytes) { return at >= 0x10000 && (!g_cut || g_cut < at || g_cut >= at + bytes); };   // the rest is ours
        const auto r = f();
        own_read::snapshot_span = nullptr;
        return r;
    }
    Plan plan() const { return with_memory([&] { return own_graph::plan(addr(graph), *look); }); }
    bool same(size_t n, uint32_t code) const { return with_memory([&] { return look->same(n, list[n], code); }); }
};
// 0 depth, 1 colour, 2 surfaces, 3 shadows, 4 the depth in the output's size, 5 the menus, 6 the finished picture, 7 exposure
std::vector<Made::Pass> outside() {
    return {{kClears, {0, 1}}, {kShadow, {3}}, {kDepth, {0}}, {kSurfaces, {0, 2}}, {kLight, {0, 1, 2, 3}}, {kExposure, {1, 7}}, {kShapes, {0, 1}},
            {kDepthCopy, {0, 4}}, {kMenus, {5}}, {kCurve, {1, 6}}, {kSharp, {6}}, {kCapture, {}}, {kEnd, {5}}};
}
std::vector<Made::Pass> with(size_t at, Made::Pass p) {
    auto g = outside();
    g.insert(g.begin() + static_cast<ptrdiff_t>(at), std::move(p));
    return g;
}
bool all_ours(const Plan& p) { return p.leaves_out() && p.replaces() && !p.user && !p.after; }
bool needs_scene(const Plan& p, uint32_t pass, Why why = Why::Used) { return p.replaces() && !p.leaves_out() && p.scene == why && p.user == pass; }
bool not_read(const Plan& p, uint32_t pass) { return !p.replaces() && !p.leaves_out() && p.picture == Why::NotFollowed && p.after == pass; }
}  // namespace

NXTEST(renderer_addresses_belong_to_one_complete_build) {
    const std::string old_id = "DB93B0125F4850601D61C3EDDE012F8EB2ECFE77";
    const std::string new_id = "BDE67CF40E0FE77113188F3AA9D01DD545C6B536";
    CHECK(!own_table("", kMain));
    CHECK(!own_table(new_id.substr(0, 39), kMain));
    CHECK(!own_table(old_id + "0", kMain));
    CHECK(!own_table(new_id + std::string(23, '0') + '1', kMain));
    CHECK(!own_table(std::string(40, '0'), kMain));
    CHECK(!own_table(old_id, kMain + 4096));
    CHECK(!own_table(new_id, 0));
    const auto check = [](const std::string& id, uint32_t expected) {
        const Own* table = own_table(id, kMain);
        CHECK(table);
        if (!table) return;
        CHECK(own_table(id + std::string(24, '0'), kMain) == table);
        // Check every address, including its position. Swapping two valid offsets can select the wrong object.
        uint32_t hash = 2166136261u;
        for (uint32_t offset : std::bit_cast<std::array<uint32_t, 173>>(*table)) {
            CHECK(offset != 0);
            hash = (hash ^ offset) * 16777619u;
        }
        CHECK_EQ(hash, expected);
    };
    check(old_id, 0xc278df40u);
    check(new_id, 0x112dd5eau);
}

NXTEST(graph_roles_follow_the_selected_build) {
    REQUIRE(code_there());
    using namespace own_graph;
    const Own* old = g_build.own;
    const Own* current = own_table("BDE67CF40E0FE77113188F3AA9D01DD545C6B536", kMain);
    REQUIRE(old && current);
    CHECK(!own_snapshot_table(kMain));
    CHECK(own_snapshot_table(kMain + 0xb6fbac) == old);
    CHECK(own_snapshot_table(kMain + 0xb75f6c) == current);
    for (const Own* build : {old, current}) {
        g_build.own = build;
        size_t other = 0, sync = 0;
        for (size_t i = 0; i < Own::PassCount; ++i) {
            CHECK_EQ(name_index(build->pass[i]), i);
            other += kind_of(build->pass[i]) == Kind::Other;
            sync += kind_of(build->pass[i]) == Kind::Sync;
        }
        CHECK_EQ(other, 12u);
        CHECK_EQ(sync, 2u);
        CHECK_EQ(std::size(kPassKinds), 69u);
        CHECK(kind_of(build->pass[Own::TaskSSR]) == Kind::Scene);
    }
    CHECK(std::strcmp(pass_name(0xbb5810), "TaskDepth") == 0);
    CHECK(kind_of(0xbaf410) == Kind::Other);
    CHECK(kind_of(0xbaf410, *old) == Kind::Scene);
    CHECK_EQ(name_index(0xbaf410, *old), size_t{Own::TaskDepth});
    CHECK(kind_of(0xbaa580) == Kind::Scene);  // a different pass here than in the older build
    for (uint32_t body : {0xbaef80u, 0xbaf8a0u, 0xbaddc0u, 0xbb01c0u, 0xbb0d30u, 0xba8b80u, 0xba94a0u, 1u}) {
        const size_t i = kind_index(0xbae760, [&] { return body; });
        CHECK(i < std::size(kPassKinds) && kPassKinds[i].kind == ((body == 0xbaef80 || body == 0xbaf8a0) ? Kind::Draws : Kind::Scene));
    }
    auto graph = outside();
    for (auto& step : graph) {
        const auto* at = std::find(std::begin(old->pass), std::end(old->pass), step.code);
        if (at != std::end(old->pass)) step.code = current->pass[at - old->pass];
    }
    CHECK(all_ours(Made(graph).plan()));
    g_build.own = old;
}

NXTEST(a_scene_that_only_we_replace) {
    REQUIRE(code_there());
    const Plan p = Made(outside()).plan();
    CHECK(all_ours(p));
    CHECK_EQ(p.views, 1u);
    CHECK_EQ(p.unknown[0], 0u);
    CHECK(std::strcmp(own_graph::pass_name(kDepth), "TaskDepth") == 0);
    const Made at_two(outside());
    CHECK_EQ(at_two.plan().depth, at_two.list[2]);
    CHECK(p.seen[0] | p.seen[1]);
    auto end = outside();                    // the 2D layer's last pass takes the finished picture, which is ours by then
    end.back().uses.push_back(6);
    CHECK(all_ours(Made(end).plan()));
    auto indoors = outside();                // no shadows, no light, no exposure
    indoors.erase(indoors.begin() + 4, indoors.begin() + 6);
    indoors.erase(indoors.begin() + 1);
    CHECK(all_ours(Made(indoors).plan()));
}

NXTEST(the_game_uses_its_scene) {
    REQUIRE(code_there());
    struct Case { uint32_t pass; std::vector<int> uses; bool used; };
    for (const Case& k : {Case{kNobodyKnows, {2}, true}, Case{kNobodyKnows, {1, 9}, true}, Case{kMenus, {1}, true}, Case{kNobodyKnows, {0, 5}, true}, Case{kBlur, {1, 9}, true},
                          Case{kNobodyKnows, {5}, false}, Case{kNobodyKnows, {}, false},          // it has nothing to do with the scene
                          Case{kEffects2D, {5}, false}, Case{kEffects2D, {1}, false}}) {
        auto g = with(8, {k.pass, k.uses});
        const Plan p = Made(g).plan();
        CHECK(k.used ? needs_scene(p, k.pass) : all_ours(p));
        CHECK_EQ(p.unknown[0], k.pass == kNobodyKnows ? k.pass : 0u);
        g[8].on = false;                     // switched off: the graph does not run it
        CHECK(all_ours(Made(g).plan()));
    }
    auto late = outside();                   // menus that look at the depth of the scene in the output's size
    late[8].uses.push_back(4);
    CHECK(needs_scene(Made(late).plan(), kMenus));
    // Through a third pass: 2D effects that take the scene's picture and leave something for the menus.
    auto g = with(8, {kEffects2D, {1, 9}});
    g[9].uses.push_back(9);
    CHECK(needs_scene(Made(g).plan(), kMenus));
    g[8].uses = {9};                         // the same effects without the scene
    CHECK(all_ours(Made(g).plan()));
}

// What a pass uses without a pointer of its own to it, and things that are not in the graph's table.
NXTEST(uses_that_only_the_lists_have) {
    REQUIRE(code_there());
    CHECK(needs_scene(Made(with(8, {kNobodyKnows, {}, true, true, {}, {2}})).plan(), kNobodyKnows));
    CHECK(all_ours(Made(with(8, {kNobodyKnows, {}, true, true, {}, {5}})).plan()));
    auto g = with(8, {kNobodyKnows, {kOutside}});
    CHECK(all_ours(Made(g).plan()));
    g[4].listed = {kOutside};                // the light writes what the other one reads
    CHECK(needs_scene(Made(g).plan(), kNobodyKnows));
    // Pointers without an entry in the lists count too, up to the last one of the inputs.
    CHECK(needs_scene(Made(with(8, {kNobodyKnows, {}, true, true, {}, {}, {1}})).plan(), kNobodyKnows));
    CHECK(needs_scene(Made(with(8, {kNobodyKnows, {}, true, true, {}, {}, {1}, 0x560, {}, 0x500})).plan(), kNobodyKnows));   // far behind
    CHECK(all_ours(Made(with(8, {kNobodyKnows, {5}, true, true, {1}, {}, {}, 0x560, {}, 0x500})).plan()));
}

NXTEST(what_comes_after_the_finished_picture) {
    REQUIRE(code_there());
    const auto theirs = [](const Plan& p, uint32_t pass) { return !p.replaces() && !p.leaves_out() && p.picture == Why::AfterFinished && p.after == pass; };
    CHECK(theirs(Made(with(11, {kNobodyKnows, {}})).plan(), kNobodyKnows));
    CHECK(theirs(Made(with(11, {kMenus, {6}})).plan(), kMenus));
    CHECK(all_ours(Made(with(11, {0xbd3730, {}})).plan()));              // known, and it uses nothing
    CHECK(theirs(Made(with(11, {kEffects2D, {6}})).plan(), kEffects2D));   // it draws on the finished picture: ours would hide that
    CHECK(theirs(Made(with(11, {0xbc1840, {6}})).plan(), 0xbc1840));       // a filter after the tone curve
    CHECK(all_ours(Made(with(11, {kEffects2D, {5}})).plan()));
    CHECK(all_ours(Made(with(12, {kNobodyKnows, {6}})).plan()));         // after ours went in
    CHECK(not_read(Made(with(11, {kMenus, {}, true, false})).plan(), kMenus));   // nobody knows what it does

    // One reason does not hide the other: a pass that needs the scene, and later one that works on the finished picture.
    auto both = with(11, {kNobodyKnows, {6}});
    both.insert(both.begin() + 8, {kBlur, {1, 9}});
    const Plan p = Made(both).plan();
    CHECK(theirs(p, kNobodyKnows));
    CHECK(p.scene == Why::Used);
    CHECK_EQ(p.user, kBlur);
    auto one = with(11, {kNobodyKnows, {1}});   // the same pass for both
    CHECK(theirs(Made(one).plan(), kNobodyKnows));
    CHECK_EQ(Made(one).plan().user, kNobodyKnows);
}

// Ground that the player must not see: without the game's cover our picture would show all of it.
NXTEST(hidden_ground_is_the_games) {
    REQUIRE(code_there());
    constexpr uint32_t kHides = 0xbbdc30;
    const auto gated = [](const Plan& p) { return !p.replaces() && !p.leaves_out() && p.picture == Why::HiddenGround && p.after == kHides; };
    auto g = with(6, {kHides, {0, 1, 8}, true, true, {}, {}, {}, 0x560, {}, 0x4f0});
    Made m(g);
    Plan p = m.plan();
    CHECK(gated(p));
    CHECK_EQ(p.hidden, m.list[6]);
    p.covered(0);                            // explicit opt-out keeps the game's scene available even with our cover
    CHECK(p.replaces() && !p.leaves_out() && p.scene == Why::Used && p.user == kHides);
    p = m.plan();
    p.covered(2);
    CHECK(all_ours(p) && p.hidden == m.list[6]);
    CHECK(!m.same(6, kDepth));               // the pass changed after planning
    for (const auto& extra : {Made::Pass{kNobodyKnows, {8}}, Made::Pass{kBlur, {9}}, Made::Pass{kHides, {9}, false}}) {
        auto other = g;
        other.insert(other.begin() + 7, extra);
        p = Made(other).plan();
        p.covered(2);
        CHECK(p.replaces() && !p.leaves_out());
    }
    auto two = g;
    two.insert(two.begin() + 7, {kDepth, {0}});
    p = Made(two).plan();
    p.covered(2);
    CHECK(!p.replaces() && !p.leaves_out() && p.picture == Why::Views);
    g[6].uses = {};                          // whatever it uses, it runs
    CHECK(gated(Made(g).plan()));
    g[6].closure = false;
    p = Made(g).plan();
    p.covered(2);                            // the cover of ours does not lift this
    CHECK(not_read(p, kHides));
    g[6].on = false;                         // in the graph, but it does not run
    p = Made(g).plan();
    CHECK(all_ours(p));
    CHECK_EQ(p.hidden, 0u);
    g.erase(g.begin() + 6);
    CHECK(all_ours(Made(g).plan()));

    g = with(6, {kHides, {0, 1}});           // two of them: nobody can say which one ours stands for
    g.insert(g.begin() + 7, g[6]);
    p = Made(g).plan();
    CHECK(gated(p));
    CHECK_EQ(p.hidden, 0u);
    CHECK(p.several_covers);
    p.covered(2);
    CHECK(gated(p));

    g = with(6, {kHides, {0, 1}});           // another reason stays when ours covers the ground
    g.insert(g.begin() + 12, {kNobodyKnows, {6}});
    p = Made(g).plan();
    p.covered();
    CHECK(!p.replaces() && p.picture == Why::AfterFinished);
    p = Made(outside()).plan();              // nothing hidden, nothing to lift
    p.covered();
    CHECK(all_ours(p));
    p.keep_hidden();                       // an earlier view of this battle failed
    CHECK(!p.replaces() && !p.leaves_out() && !p.held);
}

// Shapes and models of the user interface: those that go into the scene, and the group of each pass of shapes.
NXTEST(markers_in_the_scene) {
    REQUIRE(code_there());
    auto g = outside();
    g.insert(g.begin() + 8, {{kShapes, {1}}, {0xb9f030, {0, 1}}, {kShapes, {5}}, {kShapes, {}}, {kShapes, {0, 1}, false}});
    Made m(g);
    CHECK(m.plan().replaces());
    const size_t in[] = {6, 8, 9}, out[] = {10, 11, 12, g.size(), g.size() + 1};
    for (const size_t n : in) CHECK(m.look->in_scene(n));
    for (const size_t n : out) CHECK(!m.look->in_scene(n));
    for (const int32_t group : {0, 1, 2, 7}) {
        std::memcpy(m.nodes[6].bytes + g[6].end - own_graph::kClosure + 8, &group, sizeof group);
        CHECK_EQ(m.with_memory([&] { return own_graph::shapes_group(m.list[6]); }), group);
    }
    CHECK_EQ(m.with_memory([&] { return own_graph::shapes_group(8); }), -1);
    g_cut = m.list[6] + g[6].end;            // the pointer to it cannot be read
    CHECK_EQ(m.with_memory([&] { return own_graph::shapes_group(m.list[6]); }), -1);
    g_cut = 0;
}

// The battle's pass that adds to the picture of people: it is no reason to keep the scene, and what it is about to draw is counted.
NXTEST(more_people_for_the_mask) {
    REQUIRE(code_there());
    constexpr uint32_t kPass = 0xbb2dd0, kLook = 28;
    auto g = with(6, {kPass, {0, 1}});
    Made m(g);
    CHECK(all_ours(m.plan()));
    CHECK(m.look->in_scene(6));
    CHECK(own_graph::kPassKinds[own_graph::kind_index(kPass, [] { return 1u; })].kind == own_graph::Kind::Into);   // it always runs
    CHECK(needs_scene(Made(with(6, {kNobodyKnows, {0, 1}})).plan(), kNobodyKnows));   // any other pass is one

    struct alignas(8) Row { uint8_t bytes[80] = {}; };
    std::vector<Row> first(256), second(256), more(3);
    const auto set = [](Row& r, uint32_t look, uint8_t state) { std::memcpy(r.bytes + 60, &look, 4); r.bytes[64] = state; };
    uint64_t pieces[6] = {addr(first.data()), 0, 0, addr(second.data())}, store = addr(pieces), extra[] = {addr(&more[0]), addr(&more[1]), addr(&more[2])};
    uint64_t list[12] = {addr(&store), 0, 0, addr(extra), addr(extra + 3)}, draws[6] = {0, 0, 0, 0, 0, addr(list)}, closure[2] = {0, addr(draws)};
    uint8_t* const node = m.nodes[6].bytes;
    std::memcpy(node + own_graph::kFirstInput + 24, &kLook, sizeof kLook);
    const uint64_t to = addr(closure);
    std::memcpy(node + g[6].end, &to, sizeof to);
    const auto count = [&] { return m.with_memory([&] { return own_graph::map_people(m.list[6]); }); };
    CHECK_EQ(count(), 0);
    set(more[1], kLook, 0x08);
    set(more[2], kLook, 0x18);               // switched off
    CHECK_EQ(count(), 1);
    set(first[255], kLook, 0);
    set(second[0], kLook, 0);
    set(second[1], kLook, 0);
    CHECK_EQ(count(), 1);                    // no rows in pieces yet: what lies there is of another frame
    list[9] = 257;
    CHECK_EQ(count(), 3);
    g_cut = pieces[3] + 60;
    CHECK_EQ(count(), -1);
    g_cut = 0;
    list[9] = 65537;
    CHECK_EQ(count(), -1);
    list[9] = 0;
    list[4] = list[3] - 8;
    CHECK_EQ(count(), -1);
    list[4] = list[3] + 4;
    CHECK_EQ(count(), -1);
}

NXTEST(other_kinds_of_graphs) {
    REQUIRE(code_there());
    const std::vector<Made::Pass> menu = {{kMenus, {5}}, {kCapture, {}}, {kEnd, {5}}};
    CHECK(Made(menu).plan().picture == Why::NoScene);
    CHECK(Made({}).plan().picture == Why::NoScene);
    auto figure = outside();                 // a scene that is drawn into a texture: nothing blends menus over it
    figure.resize(figure.size() - 2);
    CHECK(Made(figure).plan().picture == Why::NoScene);
    auto split = outside();                  // two views in one graph
    split.insert(split.begin() + 5, {{kDepth, {10}}, {kLight, {10, 11}}, {kCurve, {11, 6}}});
    CHECK(Made(split).plan().picture == Why::Views);
    CHECK_EQ(Made(split).plan().views, 2u);
    CHECK(!Made(split).plan().replaces());
    split[5].on = split[7].on = false;
    CHECK(all_ours(Made(split).plan()));

    own_graph::ViewsPerFrame frames;
    CHECK(frames.only_one(1, 1));
    CHECK(frames.only_one(2, 1));
    CHECK(!frames.only_one(2, 1));           // a second one: the first is taken back
    uint32_t f = 3;
    for (; f < 2 + own_graph::ViewsPerFrame::kWait; ++f) CHECK(!frames.only_one(f, 1));
    CHECK(frames.only_one(f, 1));
    CHECK(!frames.only_one(++f, 2));
    CHECK(!frames.only_one(f + 100, 1));
    CHECK(frames.only_one(f + 1000, 1));     // after a film
}

// A pass lists a thing that the table has for earlier passes only. The two contradict each other, so it is not taken for a thing from outside.
// A menu that holds the picture: no scene, but its blur goes on, and the curve makes the finished picture from it.
NXTEST(a_picture_that_is_held) {
    REQUIRE(code_there());
    const std::vector<Made::Pass> menu = {{kBlur, {9}}, {kMenus, {5}}, {kCurve, {9, 6}}, {kSharp, {6}}, {kCapture, {}}, {kEnd, {5}}};
    Plan p = Made(menu).plan();
    CHECK(p.held && p.picture == Why::NoScene && !p.replaces() && !p.leaves_out());
    auto refused = p;
    refused.keep_hidden();
    CHECK(!refused.held && !refused.replaces() && !refused.leaves_out());
    const auto held = [&](auto change) { auto g = menu; change(g); return Made(g).plan().held; };
    CHECK(!held([](auto& g) { g[0].on = false; }));                                   // a menu without a picture behind it
    CHECK(!held([](auto& g) { g.insert(g.begin(), {kDepth, {0}}); }));                // a scene of its own
    CHECK(!held([](auto& g) { g[2].on = false; g[3].on = false; }));                  // no finished picture
    CHECK(!held([](auto& g) { g.erase(g.begin() + 4, g.end()); }));                   // no place for ours
    CHECK(!held([](auto& g) { g.insert(g.begin() + 4, {kNobodyKnows, {6}}); }));      // somebody works on it first
    CHECK(held([](auto& g) { g.insert(g.begin(), {kNobodyKnows, {5}}); }));
    CHECK(!held([](auto& g) { g.insert(g.begin(), {kNobodyKnows, {5}, true, false}); }));   // it is not known what this one works on
    // Ground is hidden on it: that is not in our last picture
    constexpr uint32_t kHides = 0xbbdc30;
    for (const size_t at : {0, 1, 2, 4}) {
        CHECK(!held([&](auto& g) { g.insert(g.begin() + static_cast<ptrdiff_t>(at), {kHides, {9}}); }));
        CHECK(!held([&](auto& g) { for (int i = 0; i < 2; ++i) g.insert(g.begin() + static_cast<ptrdiff_t>(at), {kHides, {9}}); }));
    }
    CHECK(!held([&](auto& g) { g.insert(g.begin(), {{kHides, {9}}, {kHides, {9}, false}}); }));
    CHECK(!Made(with(8, {kBlur, {1, 9}})).plan().held);                               // the blur comes while the scene still runs
}

// The pass that hides ground is there and off, or it cannot be read which pass is off. The picture is held, and as soon as that pass runs after all it is
// not what was looked at.
NXTEST(ground_that_is_hidden_on_a_held_picture) {
    REQUIRE(code_there());
    constexpr uint32_t kHides = 0xbbdc30;
    for (const bool readable : {true, false}) {
        Made m({{kHides, {9}, false}, {kBlur, {9}}, {kMenus, {5}}, {kCurve, {9, 6}}, {kSharp, {6}}, {kCapture, {}}, {kEnd, {5}}});
        if (!readable) g_cut = addr(&m.types[0]) + 24;
        const Plan p = m.plan();
        g_cut = 0;
        CHECK(p.held && p.may_cover && !p.hidden && !p.replaces() && !p.leaves_out());
        m.nodes[0].bytes[84] = 1;
        CHECK(!m.look->runs(0) && !m.same(0, kHides));
        for (size_t n = 1; n < m.passes.size(); ++n) CHECK(m.same(n, m.passes[n].code));
        CHECK(!m.plan().held);
    }
}

// Ours, then a frame that hides ground, then the menu: our last picture is older than what is hidden.
NXTEST(scenes_that_go_on_from_each_other) {
    own_graph::Stretch s;
    CHECK_EQ(s.goes_on(0x1000, false, 7), 7u);
    CHECK(s.goes_on(0x1000, false, 8) == 7 && s.goes_on(0x1000, false, 9) == 7);
    CHECK(s.goes_on(0x1000, true, 10) == 10 && s.goes_on(0x1000, false, 11) == 10);   // a cut
    CHECK(s.goes_on(0x2000, false, 12) == 12 && s.goes_on(0x2000, false, 13) == 12);  // another view
    CHECK(s.goes_on(0, false, 14) == 14 && s.goes_on(0, false, 15) == 15);            // not readable
    CHECK(s.goes_on(0x2000, false, 16) == 16 && s.goes_on(0x2000, false, 17) == 16);

    // From the graph's argument: as the game lays it out.
    struct { alignas(8) std::array<uint8_t, 0x600> argument = {}, view = {}, frame = {}, inputs = {}, holder = {}, ring = {}; } m;
    const auto put = [](auto& at, size_t offset, uint64_t v) { std::memcpy(at.data() + offset, &v, sizeof v); };
    put(m.argument, 16, addr(m.view.data()) + 0x528);
    put(m.view, 0x18, addr(m.frame.data()));
    put(m.view, 0x288, addr(m.ring.data()));
    put(m.inputs, 0, addr(m.holder.data()));
    put(m.holder, 40, addr(m.ring.data()) + 40);
    const auto start = [&] { return own_read::own_view_start(addr(m.argument.data()), addr(m.inputs.data())); };
    CHECK(start().view == addr(m.view.data()) && !start().anew);
    m.frame[0x140] = 1;
    CHECK(start().view == addr(m.view.data()) && start().anew);
    m.frame[0x140] = 0;
    m.argument[120] = 1;
    CHECK(start().anew);
    m.argument[120] = 0;
    put(m.view, 0x288, addr(m.ring.data()) + 8);   // the camera that the depth pass gets is another view's
    CHECK(!start().view && !start().anew);
    put(m.view, 0x288, addr(m.ring.data()));
    CHECK(start().view);
    CHECK_EQ(own_read::own_view_start(addr(m.argument.data()), own_graph::kFirstInput).view, 0ull);   // no depth pass
    put(m.view, 0x18, 0);
    CHECK_EQ(start().view, 0ull);
    CHECK_EQ(own_read::own_view_start(0, addr(m.inputs.data())).view, 0ull);
}

// A camera that says "another camera" in every picture is cut once, and where it leaps.
NXTEST(a_camera_that_always_says_it_is_another) {
    using Is = own_graph::CameraCuts::Is;
    own_graph::CameraCuts cuts;
    own_graph::CameraPose here = {{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0}, {1, 2, 0, 0}, true};
    const auto next = [&](uint64_t view, bool said, uint32_t frame) {   // asked before the reading and after it, and read twice: always the same
        const Is is = cuts.ask(view, said, frame, here);
        CHECK(cuts.note(view, said, frame, here) == is);
        CHECK(cuts.note(view, said, frame, here) == is && cuts.ask(view, said, frame, here) == is);
        return is;
    };
    CHECK(next(1, false, 1) == Is::None);
    CHECK(next(1, true, 2) == Is::Cut);
    CHECK(next(1, false, 3) == Is::None);
    CHECK(next(1, true, 4) == Is::Cut);
    uint32_t frame = 5;
    for (; frame < 300; ++frame) CHECK(next(1, true, frame) == Is::Goes);
    CHECK(cuts.ask(1, true, 300, here) == Is::Goes);       // only asked: that says nothing about the next one
    CHECK(next(1, false, 300) == Is::None);
    CHECK(next(1, true, 301) == Is::Cut);
    CHECK(next(1, true, 302) == Is::Goes);
    // A frame that nobody saw: there may have been anything in it.
    CHECK(next(1, true, 304) == Is::Cut);
    CHECK(next(1, true, 305) == Is::Goes);
    CHECK(next(1, true, 303) == Is::Cut);                  // an older one
    CHECK(next(1, true, 304) == Is::Goes);
    // Two pictures of one frame with two cameras, and one that says nothing after one that does.
    here.rows[3] += 3;
    CHECK(next(1, true, 304) == Is::Cut);
    CHECK(cuts.note(1, false, 304, here) == Is::None && next(1, true, 304) == Is::Cut);
    CHECK(next(1, true, 305) == Is::Goes);
    // What a camera can do from one frame to the next, and what makes it another one. Each is back again after that.
    frame = 306;
    const auto after = [&](const own_graph::CameraPose& p) {
        const own_graph::CameraPose usual = std::exchange(here, p);
        const Is is = next(1, true, frame++);
        CHECK(next(1, true, frame++) == (p.read && std::isfinite(p.rows[0]) && std::isnormal(p.lens[0]) && std::isnormal(p.lens[1]) ? Is::Goes : Is::Cut));
        here = usual;
        next(1, true, frame++);
        CHECK(next(1, true, frame++) == Is::Goes);
        return is;
    };
    const auto turned = [&](std::array<float, 3> about, float degrees) {      // where it stands, about a line through it
        const float by = degrees * 3.14159265f / 180, c = std::cos(by), s = std::sin(by), n = std::hypot(about[0], about[1], about[2]);
        for (float& v : about) v /= n;
        own_graph::CameraPose p = here;
        for (int a = 0; a < 3; ++a) {
            const int b = (a + 1) % 3, d = (a + 2) % 3;
            for (int i = 0; i < 4; ++i) {
                const float along = about[0] * here.rows[i] + about[1] * here.rows[4 + i] + about[2] * here.rows[8 + i];
                p.rows[a * 4 + i] = c * here.rows[a * 4 + i] + s * (about[b] * here.rows[d * 4 + i] - about[d] * here.rows[b * 4 + i]) + (1 - c) * along * about[a];
            }
        }
        return p;
    };
    const auto with = [&](auto change) {
        own_graph::CameraPose p = here;
        change(p);
        return p;
    };
    CHECK(after(here) == Is::Goes);
    for (int axis = 0; axis < 3; ++axis) {
        CHECK(after(with([&](auto& p) { p.rows[axis * 4 + 3] += 0.45f; })) == Is::Goes);
        CHECK(after(with([&](auto& p) { p.rows[axis * 4 + 3] += 0.55f; })) == Is::Cut);
    }
    // Its own axes, one of them a roll, and lines between them: the same angle about each.
    for (const std::array<float, 3> about : {std::array{1.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f}, {0.0f, 0.0f, 1.0f}, {1.0f, 1.0f, 1.0f}, {1.0f, -1.0f, 0.0f}, {-1.0f, 2.0f, 3.0f}})
        for (const float side : {1.0f, -1.0f}) {
            CHECK(after(turned(about, 9.5f * side)) == Is::Goes);
            CHECK(after(turned(about, 10.5f * side)) == Is::Cut);
        }
    for (int i = 0; i < 2; ++i) {
        CHECK(after(with([&](auto& p) { p.lens[i] *= 1.08f; })) == Is::Goes);
        CHECK(after(with([&](auto& p) { p.lens[i] *= 1.15f; })) == Is::Cut);
        CHECK(after(with([&](auto& p) { p.lens[i] /= 1.15f; })) == Is::Cut);
        CHECK(after(with([&](auto& p) { p.lens[2 + i] += 0.001f; })) == Is::Goes);   // the upscaler's jitter
        CHECK(after(with([&](auto& p) { p.lens[2 + i] -= 0.2f; })) == Is::Cut);
        for (const float none : {0.0f, INFINITY, NAN}) CHECK(after(with([&](auto& p) { p.lens[i] = none; })) == Is::Cut);   // no lens, and none goes on from it
    }
    CHECK(after(with([](auto& p) { p.read = false; })) == Is::Cut);
    CHECK(after(with([](auto& p) { p.rows[0] = NAN; })) == Is::Cut);
    // Two views in turn, each with its own: neither is seen in each frame.
    CHECK(next(2, false, frame) == Is::None);
    CHECK(next(2, true, frame + 1) == Is::Cut);
    CHECK(next(1, true, frame) == Is::Goes);
    CHECK(next(2, true, frame + 2) == Is::Goes);
    CHECK(next(1, true, frame + 2) == Is::Cut);
    // Its first picture, also after so many others that it was forgotten.
    for (uint64_t view = 3; view < 9; ++view) CHECK(next(view, true, frame + 3) == Is::Cut);
    CHECK(next(1, true, frame + 3) == Is::Cut);
}

NXTEST(whose_picture_is_held) {
    REQUIRE(code_there());
    const Plan scene = Made(outside()).plan(), hides = Made(with(8, {0xbbdc30, {0, 1}})).plan();
    const Plan menu = Made({{kBlur, {9}}, {kMenus, {5}}, {kCurve, {9, 6}}, {kSharp, {6}}, {kCapture, {}}, {kEnd, {5}}}).plan(), empty = Made({{kMenus, {5}}, {kCapture, {}}, {kEnd, {5}}}).plan();
    REQUIRE(menu.held && !empty.held);
    own_graph::LastScene last;
    CHECK(!last.holds(menu));                // no scene yet
    const auto after = [&](const Plan& p, bool only_one = true) { last.ran(p, p.replaces() && only_one); return last.holds(menu); };
    CHECK(after(scene) && !last.holds(scene) && !last.holds(empty));
    CHECK(after(menu) && after(empty));      // no scene of their own: it stays the one before
    CHECK(!after(hides) && !after(menu));
    CHECK(after(scene));
    Plan ours = hides;
    ours.covered();
    CHECK(after(ours));                      // ours hid the same ground
    Plan held = menu;
    held.keep_hidden();                      // lost the pattern on the render thread
    CHECK(!last.holds(held));
    last.given_back();
    CHECK(!after(menu));
    CHECK(after(scene));
    CHECK(!after(scene, false));             // one of two views
    CHECK(after(scene) && !after(Plan{}) && !after(menu));   // it could not be read
    CHECK(after(scene));
    last.given_back();                       // while the menu held it, or in the scene itself
    CHECK(!last.holds(menu) && !after(menu));
    CHECK(after(scene));
}

NXTEST(a_thing_past_its_time) {
    REQUIRE(code_there());
    auto g = with(8, {kNobodyKnows, {}, true, true, {}, {12}});
    g[4].uses.push_back(12);                 // a thing of the scene up to pass 4
    CHECK(not_read(Made(g, {{12, 1, 4}}).plan(), kNobodyKnows));
    CHECK(needs_scene(Made(g, {{12, 1, 8}}).plan(), kNobodyKnows));
    CHECK(not_read(Made(g, {{12, 1, 4}, {12, 9, 9}}).plan(), kNobodyKnows));
    CHECK(all_ours(Made(g, {{12, 1, 4}, {12, 8, 9}}).plan()));   // its own row for this pass
    g[4].uses.back() = 13;                   // whoever had it before
    CHECK(not_read(Made(g, {{12, 1, 4}}).plan(), kNobodyKnows));
}

// A pass that hides ground is there but switched off: it could still be switched on, which counts where passes are not called.
NXTEST(ground_that_could_still_be_hidden) {
    REQUIRE(code_there());
    CHECK(!Made(outside()).plan().may_cover);
    const Plan off = Made(with(8, {0xbbdc30, {1}, false})).plan();
    CHECK(off.may_cover && all_ours(off));
    CHECK(!Made(with(8, {kNobodyKnows, {5}, false})).plan().may_cover);
    const Plan on = Made(with(8, {0xbbdc30, {0, 1}})).plan();
    CHECK(on.picture == Why::HiddenGround && !on.replaces());
    Made lost(with(8, {kNobodyKnows, {5}, false}));   // it cannot be read which pass this is
    lost.types[8][3] = 0;
    CHECK(!lost.plan().may_cover);           // no pass at all: nothing that hides ground
    g_cut = addr(&lost.types[8]) + 24;
    const Plan p = lost.plan();
    g_cut = 0;
    CHECK(p.may_cover && all_ours(p));
}

// Every reason is told, not only the first one.
NXTEST(all_that_speaks_against_ours) {
    REQUIRE(code_there());
    using Told = std::vector<std::pair<Why, uint32_t>>;
    const auto told = [](const Plan& p, bool only_one, bool leave_out) {
        Told t;
        p.reasons(only_one, leave_out, [&](Why w, uint32_t pass) { t.push_back({w, pass}); });
        return t;
    };
    auto both = with(11, {kNobodyKnows, {6}});
    both.insert(both.begin() + 8, {kBlur, {1, 9}});
    const Plan p = Made(both).plan();
    CHECK(told(p, true, true) == Told({{Why::AfterFinished, kNobodyKnows}, {Why::Used, kBlur}}));
    CHECK(told(p, true, false) == Told({{Why::AfterFinished, kNobodyKnows}}));
    CHECK(told(p, false, true) == Told({{Why::Views, 0}, {Why::AfterFinished, kNobodyKnows}, {Why::Used, kBlur}}));
    const Plan good = Made(outside()).plan();
    CHECK(told(good, true, true).empty());
    CHECK(told(good, false, true) == Told({{Why::Views, 0}}));
    CHECK(told(Plan(), true, true) == Told({{Why::NotReadable, 0}}));
}

// What only looks like a use: a pointer that is left from an earlier pass's time, or lies behind the node.
NXTEST(pointers_that_mean_nothing) {
    REQUIRE(code_there());
    CHECK(all_ours(Made(with(8, {kNobodyKnows, {5}, true, true, {1}})).plan()));
    CHECK(all_ours(Made(with(8, {kNobodyKnows, {5}, true, true, {}, {}, {}, 0xd8, {1}})).plan()));   // behind its outputs
    auto chain = with(8, {kEffects2D, {5}, true, true, {}, {}, {}, 0xd8, {1}});   // nor does it make the 2D layer a thing of the scene
    chain.insert(chain.begin() + 9, {kNobodyKnows, {5}});
    CHECK(all_ours(Made(chain).plan()));
    auto g = with(8, {kNobodyKnows, {5}, true, true, {}, {}, {12}});   // 12 stood for a thing of the scene up to pass 4
    CHECK(all_ours(Made(g, {{12, 1, 4}}).plan()));
    CHECK(all_ours(Made(g, {{12, 1, 8}}).plan()));     // the same time, but the scene does not use it
    g[4].uses.push_back(12);
    CHECK(all_ours(Made(g, {{12, 1, 4}}).plan()));
    CHECK(needs_scene(Made(g, {{12, 1, 8}}).plan(), kNobodyKnows));
    CHECK(all_ours(Made(g, {{12, 1, 4}, {12, 8, 9}}).plan()));   // one address for two things, one after the other
    g[8] = {kFence, {}, true, false, {}, {12, 1, 2}};            // a sync keeps things alive in its lists, and uses none
    CHECK(all_ours(Made(g, {{12, 1, 8}}).plan()));
}

// Whatever cannot be read whole may use anything.
NXTEST(passes_that_cannot_be_followed) {
    REQUIRE(code_there());
    CHECK(not_read(Made(with(8, {kNobodyKnows, {5}, true, false})).plan(), kNobodyKnows));   // its code begins otherwise
    CHECK(all_ours(Made(with(8, {kNobodyKnows, {5}, false, false})).plan()));                                     // it does not run
    auto g = outside();
    g[4].closure = false;                    // nor is it known then what the scene makes
    CHECK(not_read(Made(g).plan(), kLight));
    g = outside();
    g[3].uses = {};
    CHECK(needs_scene(Made(g).plan(), kSurfaces, Why::UsesNothing));   // a pass of the scene that seems to use nothing
    for (const uint32_t end : {80u, 112u, static_cast<uint32_t>(own_graph::kFarthest) + 8}) {   // an end where none can be
        Made m(with(8, {kNobodyKnows, {5}}));
        m.passes[8].end = end;
        CHECK(not_read(m.plan(), kNobodyKnows));
    }
    for (const uint32_t outputs : {80u, 0xc0u}) {
        Made m(with(8, {kNobodyKnows, {5}}));
        m.passes[8].outputs = outputs;
        CHECK(not_read(m.plan(), kNobodyKnows));
    }
    // Not read when the graph was looked at, and not when the pass runs: that is not the same thing twice.
    Made twice(with(8, {kNobodyKnows, {5}}));
    CHECK(all_ours(twice.plan()) && twice.same(8, kNobodyKnows));
    g_cut = twice.list[8] + own_graph::kUses;
    CHECK(!twice.same(8, kNobodyKnows));
    CHECK(not_read(twice.plan(), kNobodyKnows));
    CHECK(!twice.same(8, kNobodyKnows));
    g_cut = 0;
    CHECK(!twice.same(8, kNobodyKnows));     // it was not known then
    const Made m(with(8, {kNobodyKnows, {5}}));
    const uint64_t node = m.list[8], kept = m.lists[17].size() ? addr(m.lists[17].data()) : addr(m.lists[16].data());
    for (const uint64_t cut : {node + 0xa8, node + 0xd8, node + own_graph::kUses, kept, kMain + kNobodyKnows + own_graph::kLoadsClosure}) {   // memory that ends in the middle of it
        g_cut = cut;
        CHECK(not_read(m.plan(), kNobodyKnows));
    }
    g_cut = 0;
    CHECK(all_ours(m.plan()));
    for (const uint64_t odd : {uint64_t{8}, uint64_t{0}, kept + 4, kept + own_graph::kMostUses * 8 + 8}) {   // lists that make no sense
        Made k(with(8, {kNobodyKnows, {5}}));
        const uint64_t from = k.lists[17].size() ? addr(k.lists[17].data()) : addr(k.lists[16].data()), to = odd > 8 ? odd - kept + from : odd;
        std::memcpy(k.nodes[8].bytes + (k.lists[17].size() ? own_graph::kUses : own_graph::kMakes) + 8, &to, sizeof to);
        CHECK(not_read(k.plan(), kNobodyKnows));
    }
    for (const bool shifted : {true, false}) {   // a list that begins and ends between two words, and one with nothing in one of its places
        Made k(with(8, {kNobodyKnows, {5}}));
        const bool uses = !k.lists[17].empty();
        if (!shifted) k.lists[uses ? 17 : 16][0] = 0;
        uint64_t ends[2];
        uint8_t* const at = k.nodes[8].bytes + (uses ? own_graph::kUses : own_graph::kMakes);
        std::memcpy(ends, at, sizeof ends);
        if (shifted) for (uint64_t& e : ends) e += 4;
        std::memcpy(at, ends, sizeof ends);
        CHECK(not_read(k.plan(), kNobodyKnows));
    }
}

// Whatever a pass of the scene met is the scene's from then on: more things than are noted on the way, and those before the place where it cannot be read.
NXTEST(all_that_a_pass_met_is_the_scenes) {
    REQUIRE(code_there());
    const auto graph = [](Made::Pass scene, int used_later) {
        auto g = with(8, {kNobodyKnows, {used_later}});
        g.insert(g.begin() + 5, std::move(scene));
        return g;
    };
    for (const int most : {38, 39}) {        // with the last one: 32 in the lists, 32 pointers to them, and one pointer more than are noted
        std::vector<int> many;
        for (int t = 8; t <= most; ++t) many.push_back(t);
        const Made m(graph({kReflections, many, true, true, {}, {}, {kOutside}, 0x300, {}, 0x200}, kOutside), {{kOutside, 5, 9}});
        CHECK(needs_scene(m.plan(), kNobodyKnows));
        for (size_t n = 0; n < m.passes.size(); ++n) CHECK(m.same(n, m.passes[n].code));
    }
    const auto met_12 = [](const Plan& p) { return p.picture == Why::NotFollowed && p.after == kReflections && p.scene == Why::Used && p.user == kNobodyKnows; };
    CHECK(met_12(Made(graph({kReflections, {12}, true, false}, 12)).plan()));   // its code begins otherwise
    Made m(graph({kReflections, {12, 13}}, 12));
    CHECK(needs_scene(m.plan(), kNobodyKnows));
    REQUIRE(m.lists[10].size() == 2);
    m.lists[10][1] = 0;                      // it ends in the middle of its list
    CHECK(met_12(m.plan()));
}

NXTEST(tables_that_make_no_sense) {
    REQUIRE(code_there());
    Made m(outside());
    const auto with_head = [&](uint64_t at, uint64_t v) {
        Made k(outside());
        std::memcpy(k.graph + at, &v, sizeof v);
        return k.plan().picture;
    };
    CHECK(all_ours(m.plan()));
    CHECK(with_head(48, 0) == Why::NotReadable);
    CHECK(with_head(56, addr(m.graph) + 4) == Why::NotReadable);
    CHECK(with_head(80, 1) == Why::NotReadable);
    CHECK(with_head(80, UINT64_MAX) == Why::NotReadable);
    const Made::Row row = m.rows[0];
    for (const Made::Row bad : {Made::Row{0, row.first, row.last}, Made::Row{row.at, 5, 4}, Made::Row{row.at, -1, 4}, Made::Row{row.at, 0, 13}, Made::Row{row.at, 0, INT32_MAX}}) {
        m.rows[0] = bad;
        CHECK(m.plan().picture == Why::NotReadable);
        CHECK(!m.plan().replaces() && !m.plan().leaves_out());
    }
    m.rows[0] = row;
    CHECK(all_ours(m.plan()));

    // No table and no lists: the passes that every scene has use nothing, so it is not what we take it for.
    auto none = outside();
    for (auto& p : none) p.uses.clear();
    CHECK(Made(none).plan().picture == Why::NotReadable);

    for (const uint64_t code : {uint64_t{0}, kMain, kMain - 8, kMain + (uint64_t{1} << 33)}) {   // code outside the game
        Made k(with(8, {kNobodyKnows, {5}}));
        k.types[8][3] = code;
        CHECK(k.plan().picture == Why::NotReadable);
    }
}

// The pass that runs is compared with the one that was looked at.
NXTEST(a_graph_that_changes_while_it_runs) {
    REQUIRE(code_there());
    Made m(with(8, {kNobodyKnows, {5}, true, true, {1}}));
    CHECK(all_ours(m.plan()));
    CHECK_EQ(m.look->passes(), m.passes.size());
    CHECK(m.look->complete(m.passes.size()));
    CHECK(!m.look->complete(m.passes.size() - 1) && !m.look->complete(0) && !m.look->complete(m.passes.size() + 1));   // left on the way
    for (size_t n = 0; n < m.passes.size(); ++n) CHECK(m.look->runs(n) && m.same(n, m.passes[n].code));
    CHECK(!m.same(8, kMenus));
    CHECK(!m.same(m.passes.size(), kEnd));
    std::swap(m.list[8], m.list[9]);
    CHECK(!m.same(8, kNobodyKnows));
    std::swap(m.list[8], m.list[9]);
    Made::Node twin = m.nodes[8];            // the same pass with the same things, but nobody looked at this one
    const uint64_t looked_at = std::exchange(m.list[8], addr(&twin));
    CHECK(!m.same(8, kNobodyKnows));
    m.list[8] = looked_at;
    uint64_t& first = *reinterpret_cast<uint64_t*>(m.nodes[8].bytes + own_graph::kFirstInput);
    first = addr(&m.things[1]);              // it is given the scene's picture after all
    CHECK(!m.same(8, kNobodyKnows));
    first = addr(&m.things[5]);
    CHECK(m.same(8, kNobodyKnows));
    m.nodes[8].bytes[own_graph::kFirstInput + 16] = 7;   // something that is no image
    CHECK(m.same(8, kNobodyKnows));
    g_cut = m.list[8] + 0xa8;
    CHECK(!m.same(8, kNobodyKnows));
    g_cut = 0;
    // It holds a pointer to a thing from outside that only a later pass lists: a unit's shadow in a battle seen from above. That is no change.
    auto early = outside();
    early[1].given = {kOutside};
    early[6].listed = {kOutside, kOutside + 1};
    Made e(early);
    CHECK(all_ours(e.plan()));
    for (size_t n = 0; n < e.passes.size(); ++n) CHECK(e.same(n, e.passes[n].code));
    uint64_t& given = *reinterpret_cast<uint64_t*>(e.nodes[4].bytes + own_graph::kFirstInput);
    const uint64_t was = std::exchange(given, addr(&e.things[kOutside]));   // another one's thing instead of its own is
    CHECK(!e.same(4, kLight));
    given = was;
    CHECK(e.same(4, kLight));
    auto off = with(8, {kNobodyKnows, {5}, false});
    Made k(off);
    CHECK(all_ours(k.plan()));
    CHECK(!k.look->runs(8));
    CHECK(!k.same(8, kNobodyKnows));         // switched on since
}

// The effects' passes share one address: the code in the closure tells them apart.
NXTEST(passes_at_one_address) {
    using own_graph::kPassKinds;
    using own_graph::Kind;
    const auto kind = [](uint32_t pass, uint32_t body) { return own_graph::kind_index(pass, [&] { return body; }); };
    CHECK(kPassKinds[kind(0xba8360, 0xba8b80)].body == &Own::kEffectFirst);
    CHECK(kPassKinds[kind(0xba8360, 0xba94a0)].body == &Own::kEffectSecond);
    CHECK(kPassKinds[kind(0xba8360, 0xba79c0)].body == nullptr);
    for (const auto& p : kPassKinds) CHECK(p.pass != Own::TaskEffect || p.kind == (p.body ? Kind::Draws : Kind::Scene));   // what is not known to be a drawing one is called
    CHECK(own_graph::kind_of(0xbaeea0) == own_graph::Kind::Scene);     // called always: it writes the numbers of the lamps' grid, and who reads them on our picture is not known
    CHECK(kPassKinds[kind(0xba8360, 1)].kind == Kind::Scene);
    CHECK_EQ(kind(kBlur, 1), std::size(kPassKinds));
    REQUIRE(code_there());
    std::array<uint64_t, 7> table = {};
    table[6] = kMain + 0xba8b80;
    const auto body = [&](const Made& k, size_t n) { return k.with_memory([&] { return own_graph::closure_body(k.list[n], 0xba8360); }); };
    CHECK_EQ(body(Made({{0xba8360, {0, 1}, true, true, {}, {}, {}, 0x160}}), 0), 1u);
    const uint64_t closure[] = {addr(&table)}, elsewhere = addr(closure);
    Made in({{0xba8360, {0, 1}, true, true, {}, {}, {}, 0x160}});
    std::memcpy(in.nodes[0].bytes + 0x140, closure, 8);
    CHECK_EQ(body(in, 0), 0xba8b80u);
    std::memcpy(in.nodes[0].bytes + 0x160, &elsewhere, 8);   // a large closure lies outside the node
    std::memset(in.nodes[0].bytes + 0x140, 0, 8);
    CHECK_EQ(body(in, 0), 0xba8b80u);
    in.passes[0].closure = false;            // its code begins otherwise
    CHECK_EQ(body(in, 0), 1u);
}

// Run the installed hooks all the way from graph entry to the recording that replay receives. No device is needed.
NXTEST(cover_changes_after_depth) {
    using namespace nvn::be;
    using own_read::Addr;
    namespace sight = own_read::sight;
    REQUIRE(code_there());
    const auto& t = own_addresses();
    const Addr closure = kMain + t.kSightClosure, slot = kMain + t.kBattleSlot, type = kMain + t.kSightNode;
    struct Page {
        uint8_t* data;
        ~Page() { if (data) os::vm_release(data, 65536); }
    } table{nxtest::guest_pages(closure & ~Addr{65535})}, battle{nxtest::guest_pages(slot & ~Addr{65535})};
    REQUIRE(table.data && battle.data && (type >> 16) == (closure >> 16));
    const auto put = [](Addr at, auto value) { std::memcpy(reinterpret_cast<void*>(at), &value, sizeof value); };
    put(closure + 48, kMain + t.kSightBody);
    put(type + 24, kMain + t.pass[Own::TaskSightMapRender]);
    config_set("gfx", "own_renderer", "true");
    config_set("gfx", "own_renderer_only", "true");
    // Leave own_cover_frames unset to exercise the two-picture default through the installed hooks.
    own::configure();
    REQUIRE(own_read::own_passes_install());
    const auto previous = own_read::covers_hidden_ground.exchange(sight::covers);
    enum Change { None, ExtraMask, Unmarked, Cell, Owner, Battle };
    for (Change change : {None, ExtraMask, Unmarked, Cell, Owner, Battle}) {
        auto passes = with(6, {t.pass[Own::TaskSightMapRender], {0, 1, 8}, true, true, {}, {}, {}, 1376, {}, 1264});
        passes.insert(passes.begin() + 7, {t.pass[Own::TaskObjectRender], {0, 1}});
        Made m(passes);
        const Addr node = m.list[6];
        Made::Node task{}, owner{}, texture{};
        put(slot, addr(&owner));
        put(addr(&owner), node);
        put(addr(&task), node);
        put(addr(&owner) + 144, addr(&task));
        put(node, type);
        put(node + 1344, closure);
        put(node + 1352, addr(&owner));
        for (unsigned at : {120, 1264, 1272}) put(node + at, addr(&texture));
        put(node + 184, 2.0f);
        put(node + 188, 1.0f);
        put(addr(&task) + 568, addr(&texture));
        put(addr(&task) + 576, 1u);
        put(addr(&texture), addr(&texture));
        put(addr(&texture) + 8, kGuestMagic);
        put(addr(&texture) + 12, static_cast<uint32_t>(Texture::kKind));
        // An extra mask draw reads the depth of the game's scene.
        uint64_t row[10] = {}, extra = addr(row), list[12] = {0, 0, 0, addr(&extra), addr(&extra) + (change == ExtraMask ? 8 : 0)};
        uint64_t draws[6] = {0, 0, 0, 0, 0, addr(list)};
        put(m.list[7] + passes[7].end - own_graph::kClosure + 8, addr(draws));

        CommandBuffer cb;
        cb.rec = Ref<CmdList>(new CmdList());
        cb.recording = true;
        struct { uint64_t pad; GuestHeader header; } command{0, {&cb, kGuestMagic, static_cast<uint32_t>(CommandBuffer::kKind)}};
        const auto c = std::make_unique<::Ctx>();
        own::frame_asked();
        m.with_memory([&] {
            c->x[31] = 0x500000;
            c->x[0] = addr(m.graph);
            nx_site_inline(c.get(), kMain + t.kEnter);
            for (size_t n = 0; n < passes.size(); ++n) {
                const uint32_t pass = passes[n].code;
                if (n == 6) {
                    if (change == Cell) put(node + 196 + 100, uint8_t{255});
                    if (change == Owner) put(addr(&owner) + 144, Addr{0});
                    if (change == Battle) put(slot, Addr{0});
                }
                const Addr context = change == Unmarked && pass == kLight ? 0 : addr(&command);
                c->x[0] = m.list[n];
                c->x[1] = addr(&context);
                c->x[8] = kMain + pass;
                const size_t before = cb.rec->bytes.size();
                nx_site_inline(c.get(), kMain + t.kBefore);
                if (pass == kDepth) {
                    auto world = std::make_shared<own::Scene>();
                    world->draws.resize(1);
                    auto view = std::make_shared<own::Sight>();
                    view->frame = own::frame_number();
                    view->battle = sight::battle(true);
                    own_read::Reader reader;
                    CHECK(sight::inputs(reader, node, *view) == sight::Result::Ready);
                    world->sight = view;
                    own::publish(world);
                }
                nx_site_inline(c.get(), kMain + t.kAfter);
                if (n == 6) CHECK_EQ(cb.rec->bytes.size(), before);   // no skip marks around the game's history update
                if (pass == kDepth && before < cb.rec->bytes.size()) {
                    RecordReader r(*cb.rec);
                    r.rewind_to(cb.rec->bytes.data() + before);
                    CHECK(r.next() && r.op() == Op::OwnMark && r.payload<P_OwnMark>().mark->mark == own::Mark::SceneBegin);
                } else if (pass == kDepth) CHECK(false);
            }
            nx_site_inline(c.get(), kMain + t.kLeave);
            return 0;
        });
        RecordReader first(*cb.rec);
        if (first.next() && first.op() == Op::OwnMark) {
            const auto& graph = *first.payload<P_OwnMark>().mark->graph;
            CHECK(graph.closed.load());
            CHECK_EQ(graph.refused.load(), change == Cell || change == Owner || change == Battle);
            CHECK_EQ(graph.cover_frames, change == None ? 2u : 0u);
            if (!graph.refused.load()) CHECK(graph.read.load() && graph.place.load() && graph.finished.load());
        } else CHECK(false);
        sight::forget_battle();
    }
    own_read::covers_hidden_ground = previous;
    own_read::own_passes_remove();
    config_clear();
    own::configure();
}

// What was read at a graph's start goes when that graph ends, or is given up: not before, and nothing of the others' goes with it.
NXTEST(the_start_of_a_graph_goes_with_it) {
    REQUIRE(code_there());
    config_set("gfx", "own_renderer", "true");
    config_set("gfx", "own_renderer_parts", "world");
    own::configure();
    REQUIRE(own_read::own_passes_install());
    const Made outer(outside()), inner(outside());
    outer.with_memory([&] {
        const auto c = std::make_unique<::Ctx>();
        const auto start = [&](const Made& m, uint64_t stack, uint32_t number) {   // the hooks in the order that they were put in
            own::frame_asked();                        // two scenes in one frame would have the next tests' be the game's for a while
            c->x[31] = stack;
            c->x[0] = addr(m.graph);
            nx_site_inline(c.get(), kMain + 0xb49340);
            own_read::own_read_effects(c->x[0], 0);
            own::PlantPushes p;
            p.number = number;
            own_read::own_keep_pushes(c->x[0], p);
        };
        const auto number = [](const Made& m) {        // at its depth pass. 0: its scene is left out
            const auto at = std::make_unique<::Ctx>();
            std::array<uint64_t, 5> task = {addr(m.graph)};
            at->x[20] = addr(task.data()) + own_read::kTaskGraph;
            const own_read::Given g = own_read::own_given(*at);
            return g.cut_short ? 0 : g.pushes.number;
        };
        start(outer, 0x500000, 11);
        CHECK_EQ(number(outer), 11u);
        start(inner, 0x4f0000, 12);
        CHECK(number(outer) == 11 && number(inner) == 12);
        nx_site_inline(c.get(), kMain + 0xb49464);
        CHECK(number(outer) == 11 && number(inner) == 0);
        nx_site_inline(c.get(), kMain + 0xb49464);
        CHECK_EQ(number(outer), 0u);
        start(outer, 0x500000, 13);                    // left without its return
        start(inner, 0x500000, 14);
        CHECK(number(outer) == 0 && number(inner) == 14);
        start(inner, 0x500000, 15);                    // ... and the next one has its address
        CHECK_EQ(number(inner), 15u);
        nx_site_inline(c.get(), kMain + 0xb49464);
        CHECK_EQ(number(inner), 0u);
        return 0;
    });
    own_read::own_passes_remove();
    config_set("gfx", "own_renderer_parts", "all");
    config_set("gfx", "own_renderer", "false");
    own::configure();
}

// Something is thrown in the hooks of a graph, for want of memory or anywhere where they read the game's: it stays in there, that graph is the game's, its
// return still belongs to it, and the next graph is ours again.
NXTEST(nothing_leaves_the_hooks_of_a_graph) {
    REQUIRE(code_there());
    config_set("gfx", "own_renderer", "true");
    config_set("gfx", "own_renderer_parts", "world");
    own::configure();
    REQUIRE(own_read::own_passes_install());
    const Made m(outside());
    const Own& t = own_addresses();
    static int reads;
    m.with_memory([&] {
        const auto plain_reads = own_read::snapshot_span;
        const auto c = std::make_unique<::Ctx>();
        std::array<uint64_t, 4> list = {}, context = {addr(list.data())};
        const auto enter = [&] {
            own::frame_asked();                            // one scene in a frame
            c->x[31] = 0x500000;
            c->x[0] = addr(m.graph);
            nx_site_inline(c.get(), kMain + t.kEnter);
        };
        const auto pass = [&](size_t n) {
            c->x[0] = m.list[n];
            c->x[1] = addr(context.data());
            c->x[8] = kMain + m.passes[n].code;
            nx_site_inline(c.get(), kMain + t.kBefore);
            nx_site_inline(c.get(), kMain + t.kAfter);
        };
        const auto leave = [&] { nx_site_inline(c.get(), kMain + t.kLeave); };
        enter();                                           // the log's list of new passes, and what is made once
        CHECK(own_read::own_graph_is_ours());
        for (size_t n = 0; n < m.passes.size(); ++n) pass(n);
        leave();
        for (const bool memory : {true, false}) {
            int faults = 0, at = 0;
            for (; at < 5000; ++at) {
                const auto fired = [&] { return memory ? test::t_until_no_memory < 0 : reads < 0; };
                const auto stop = [&] {
                    test::t_until_no_memory = -1;
                    own_read::snapshot_span = plain_reads;
                };
                reads = at;
                if (memory) test::t_until_no_memory = at;
                else own_read::snapshot_span = [](own_read::Addr a, uint64_t) {
                    if (reads >= 0 && !reads--) throw std::bad_alloc();
                    return a >= 0x10000;
                };
                const uint32_t frame = own::frame_number() + 1;
                enter();
                if (fired()) CHECK(!own_read::own_graph_is_ours());
                for (size_t n = 0; n < m.passes.size(); ++n) pass(n);
                const bool before_the_end = fired();
                if (before_the_end) CHECK(!own_read::own_graph_is_ours());
                leave();
                const bool any = fired();
                stop();
                CHECK(!own_read::own_graph_is_ours() && !own_read::own_graph_may_hide_ground());
                if (before_the_end) CHECK_MSG(own::shown_in(frame) == own::Shown::Changed, own::shown_name(own::shown_in(frame)));
                enter();                                   // none of it is left
                CHECK(own_read::own_graph_is_ours());
                leave();
                CHECK(!own_read::own_graph_is_ours());
                if (!any) break;
                ++faults;
            }
            std::printf("    %d places where %s\n", faults, memory ? "there was no memory" : "reading failed");
            CHECK(faults > 0 && at < 5000);
        }
        return 0;
    });
    own_read::own_passes_remove();
    config_set("gfx", "own_renderer", "false");
    config_set("gfx", "own_renderer_parts", "all");
    own::configure();
}

// Two depth passes in one graph, the first read by the thread: the scene with more in it wins, whichever comes first, as when both are read at once.
NXTEST(two_depth_passes) {
    REQUIRE(code_there());
    config_set("gfx", "own_renderer", "true");
    config_set("gfx", "own_reading_thread", "true");
    own::configure();
    REQUIRE(own_read::own_passes_install());
    const auto world = [](size_t draws) {
        auto s = std::make_shared<own::Scene>();
        s->draws.resize(draws);
        return s;
    };
    const auto read = [&](std::vector<size_t> passes, bool can) {
        const Made m(outside());
        own::frame_asked();
        return m.with_memory([&] {
            const auto c = std::make_unique<::Ctx>();
            c->x[31] = 0x500000;
            c->x[0] = addr(m.graph);
            nx_site_inline(c.get(), kMain + 0xb49340);
            CHECK(own_read::own_graph_is_ours());
            size_t apart = 0, here = 0;
            for (const size_t draws : passes)
                own_read::own_graph_read([&]() -> std::shared_ptr<own::Reading> {
                    ++apart;
                    return can ? own::start_reading([&, draws](own::Reading&) { own::publish(world(draws)); }) : nullptr;
                }, [&] { ++here; own::publish(world(draws)); });
            CHECK_EQ(apart, size_t{1});               // the others are read here, where the larger one can be told
            CHECK_EQ(here, passes.size() - can);
            const own::FrameScene s = own_read::own_graph_scene();
            own::finish_readings(false);
            nx_site_inline(c.get(), kMain + 0xb49464);
            return s.world ? s.world->draws.size() : 0;
        });
    };
    CHECK_EQ(read({3}, true), size_t{0});             // with the thread, and the Place mark gets its Reading
    CHECK_EQ(read({3}, false), size_t{3});            // it could not start: read at once
    CHECK_EQ(read({3, 5}, true), size_t{5});
    CHECK_EQ(read({5, 3}, true), size_t{5});
    CHECK_EQ(read({2, 7, 4}, true), size_t{7});
    CHECK_EQ(read({2, 7, 4}, false), size_t{7});
    // As the game would build it, with a pass for each: that is a picture of more than one view, which stays the game's. Nothing of it goes to the thread.
    auto split = outside();
    split.insert(split.begin() + 5, {{kDepth, {10}}, {kLight, {10, 11}}, {kCurve, {11, 6}}});
    const Made two(split);
    own::frame_asked();
    two.with_memory([&] {
        const auto c = std::make_unique<::Ctx>();
        c->x[31] = 0x500000;
        c->x[0] = addr(two.graph);
        nx_site_inline(c.get(), kMain + 0xb49340);
        CHECK(!own_read::own_graph_is_ours());
        int apart = 0, here = 0;
        for (const size_t draws : {5, 3}) own_read::own_graph_read([&]() -> std::shared_ptr<own::Reading> { ++apart; return nullptr; }, [&] { ++here; own::publish(world(draws)); });
        CHECK(apart == 0 && here == 2);
        const own::FrameScene s = own_read::own_graph_scene();
        CHECK(s.world && s.world->draws.size() == 5);
        nx_site_inline(c.get(), kMain + 0xb49464);
        return 0;
    });
    own_read::own_passes_remove();
    config_set("gfx", "own_reading_thread", "false");
    config_set("gfx", "own_renderer", "false");
    own::configure();
}

NXTEST(renderer_installation_is_complete_or_off) {
    const auto saved = g_build;
    const auto previous = game::main_build_id();
    const size_t before = hook_count();
    const std::string id = "BDE67CF40E0FE77113188F3AA9D01DD545C6B536";
    const std::string old = "DB93B0125F4850601D61C3EDDE012F8EB2ECFE77";
    const std::vector<EmittedHook> sites = {
        {kMain + 0xb4f700, HookKind::Inline}, {kMain + 0xb4f7c8, HookKind::Inline},
        {kMain + 0xb4f7cc, HookKind::Inline}, {kMain + 0xb4f824, HookKind::Inline},
        {kMain + 0xb75f6c, HookKind::Mid}, {kMain + 0xc7e310, HookKind::Mid}, {kMain + 0x5cc7c0, HookKind::Inline},
    };
    struct Messages {
        LogLevel previous = log_level();
        std::vector<std::string> warnings;
        Messages() {
            log_set_level(LogLevel::Info);
            log_set_sink([](LogLevel level, const char* line, void* user) {
                auto& log = *static_cast<Messages*>(user);
                if (level == LogLevel::Warn) log.warnings.emplace_back(line);
            }, this);
        }
        ~Messages() { log_set_sink(nullptr, nullptr); log_set_level(previous); }
    } messages;
    static unsigned at, fail, depth;
    const own_read::Registrations hooks = {
        [](uint64_t pc, InlineHookFn fn, void* user) { CHECK(!own::enabled()); return ++at == fail ? 0u : hook_add_inline(pc, fn, user); },
        [](uint64_t pc, SiteHookFn fn, void* user) { CHECK(!own::enabled()); return ++at == fail ? 0u : hook_add_mid(pc, fn, user); },
        [] { CHECK(!own::enabled()); ++depth; },
    };
    const auto off = [&] {
        CHECK_EQ(hook_count(), before);
        CHECK(!own::enabled() && !own::wanted() && !own::only() && !own::draw_step_logged());
        CHECK(own::reading_mode() == own::ReadingMode::Off);
        CHECK(!own::where.load() && !own_read::covers_hidden_ground.load());
    };
    const auto refused = [&](uint64_t base = kMain, const char* warning = "at main+") {
        at = depth = 0;
        messages.warnings.clear();
        modnotice::reset_for_tests();
        own_read::install(base, hooks);
        CHECK_EQ(messages.warnings.size(), size_t{1});
        CHECK(!messages.warnings.empty() && messages.warnings.front().find(warning) != std::string::npos);
        off();
        const bool requested = config_get_bool("gfx", "own_renderer", false);
        CHECK((own::start_problem() != nullptr) == requested);
        CHECK(modnotice::stats_for_tests().posted == (requested ? 1u : 0u));
        if (requested) {
            const char* reason = own_table(game::main_build_id(), base) ? "hook" : "no {renderer} support";
            CHECK(own::start_problem() && std::strstr(own::start_problem(), reason));
            own::cannot_start(false);
            CHECK(own::start_problem() && !own::enabled());
        }
        CHECK_EQ(depth, 0u);
        own_scene_remove();
    };
    for (const char* key : {"own_renderer", "own_renderer_only", "own_renderer_uncalled", "own_step_log", "own_reading_thread", "own_draw_step_log"})
        config_set("gfx", key, "true");
    config_set("gfx", "own_renderer_parts", "all");
    config_set("gfx", "own_renderer_view", "own");
    own::configure();  // even a previous active choice must go away on refusal
    game::set_main_build_id(id + std::string(24, '0'));
    CHECK(build_select(kMain));
    CHECK(g_build.own && g_build.play.kGraphics == g_build.own->kGraphics);
    fail = 0;
    CHECK(!emitted_hooks_supplied());
    const auto no_record = [&] {
        refused(kMain, "graph entry inline hook");
        CHECK(!messages.warnings.empty() && messages.warnings.front().find("no hook record, run Set up again") != std::string::npos);
        CHECK(own::start_problem() && std::strcmp(own::start_problem(), "Using Game. This program has no record of {renderer} scene hooks. Run Set up again.") == 0);
    };
    no_record();
    game::set_main_build_id(old);   // the original update is no exception
    CHECK(build_select(kMain));
    no_record();

    // Even the original update must honour a supplied record, including an explicit refusal by the build.
    const auto check_refusal = [&](const char* reason, const char* notice) {
        refused(kMain, "graph entry inline hook");
        CHECK(own::start_problem() && std::strcmp(own::start_problem(), notice) == 0);
        CHECK(!messages.warnings.empty() && messages.warnings.front().find(reason) != std::string::npos);
    };
    set_emitted_hooks({}, {});
    check_refusal("empty record", "Using Game. This build could not verify {renderer} scene hooks. Check the Set up log and run Set up again.");
    set_emitted_hooks(old, {}, "wrong record size");
    check_refusal("wrong record size", "Using Game. The {renderer} hook record has the wrong size. Run Set up again.");
    set_emitted_hooks(old, {}, "function changed");
    check_refusal("function changed", "Using Game. Modified code blocks {renderer} scene hooks. Check the Set up log, disable the conflicting patch and run Set up again.");
    set_emitted_hooks(old, {}, "mod hook");
    check_refusal("mod hook", "Using Game. This build could not verify {renderer} scene hooks. Check the Set up log and run Set up again.");
    set_emitted_hooks(old, {}, "mod site conflict");
    check_refusal("mod site conflict", "Using Game. A mod conflicts with a {renderer} scene hook. Check the setup log, move that mod out temporarily and run Set up again.");
    set_emitted_hooks(id, sites);
    refused(kMain, "graph entry inline hook");
    const EmittedHook entry[] = {{kMain + 0xb49340, HookKind::Inline}};
    set_emitted_hooks(old, entry);
    refused(kMain, "before pass inline hook");

    game::set_main_build_id(id);
    CHECK(build_select(kMain));
    config_set("gfx", "own_renderer_view", "own");
    set_emitted_hooks(id, {});
    refused();
    for (size_t i = 0; i < sites.size(); ++i) {
        auto missing = sites;
        missing.erase(missing.begin() + i);
        set_emitted_hooks(id, missing);
        refused();
        auto wrong = sites;
        wrong[i].kind = HookKind::Entry;
        set_emitted_hooks(id, wrong);
        refused();
    }
    set_emitted_hooks(old, sites);
    refused();
    set_emitted_hooks(id, sites);
    refused(kMain + 4, "wrong main base");
    game::set_main_build_id(std::string(40, '0'));
    CHECK(!build_select(kMain));
    refused(kMain, "unknown renderer addresses");
    game::set_main_build_id(id);
    CHECK(build_select(kMain));
    for (fail = 1; fail <= 9; ++fail) {
        refused();
        CHECK_EQ(at, fail);
    }
    fail = at = 0;
    own_read::install(kMain, hooks);
    CHECK_EQ(depth, 1u);
    CHECK_EQ(hook_count(), before + 9);
    CHECK_EQ(hook_count_at(sites.front().pc, HookKind::Inline), 3u);
    CHECK(own::where.load() && own_read::covers_hidden_ground.load());
    CHECK(own::wanted() && own::only() && own::draw_step_logged());
    CHECK(!own::start_problem());
    own_scene_remove();
    CHECK_EQ(hook_count(), before);
    CHECK(own::wanted() && own::only() && own::draw_step_logged());
    CHECK(own::reading_mode() == own::ReadingMode::Thread);

    // Repeat with the hooks installed so the depth check exercises fallback before shutdown.
    own_read::install(kMain, hooks);
    CHECK_EQ(hook_count(), before + 9);
    config_set("nvn", "dynres_host", "1");
    res_dynres_install();
    CHECK(!res_host_scaling());
    own_scene_check();   // no lifted function behind the registered hook
    CHECK(own::start_problem() && std::strcmp(own::start_problem(), "Using Game. This build could not verify {renderer} scene hooks. Check the Set up log and run Set up again.") == 0);
    CHECK(res_host_scaling());
    modnotice::reset_for_tests();
    own_scene_remove();
    CHECK(own::enabled() && !own::wanted() && own::only() && own::draw_step_logged());
    CHECK(own::reading_mode() == own::ReadingMode::Thread);
    own::disable();
    off();

    config_set("gfx", "own_renderer", "false");
    set_emitted_hooks(id, {});
    refused();
    set_emitted_hooks(id, std::span(sites).first(1));
    own_read::install(kMain, hooks);
    CHECK(!own::enabled() && own_read::own_steps_hook());
    CHECK_EQ(hook_count(), before + 1);
    CHECK_EQ(depth, 0u);
    own_scene_remove();
    off();
    set_emitted_hooks({}, {});

    g_build = saved;
    game::set_main_build_id(previous);
    for (const char* key : {"own_renderer", "own_renderer_only", "own_renderer_uncalled", "own_step_log", "own_draw_step_log"})
        config_set("gfx", key, "false");
    config_set("gfx", "own_renderer_view", "own");
}
