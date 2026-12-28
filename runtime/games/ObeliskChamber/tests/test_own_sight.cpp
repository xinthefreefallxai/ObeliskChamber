// SPDX-License-Identifier: GPL-3.0-or-later
// Hidden ground. A disabled graph node and an unreadable field must never mean the same thing.
#include "ObeliskChamber_own_sight.h"
#include "own/own_sight_history.h"
#include "test_framework.h"
NXTEST_GROUP(gfx_own_sight)

using namespace nxrt;
using namespace nxrt::games::ObeliskChamber::own_read;

namespace {
struct Object {
    alignas(16) uint8_t data[1408] = {};
    Addr at() const { return reinterpret_cast<Addr>(data); }
    template<typename T> void put(unsigned offset, T v) { std::memcpy(data + offset, &v, sizeof v); }
};
struct Local {
    decltype(snapshot_span) saved = snapshot_span;
    Local() { snapshot_span = [](Addr a, uint64_t) { return a > 4096; }; }
    ~Local() { snapshot_span = saved; }
};
}  // namespace

NXTEST(active_node) {
    Local local;
    Object graph, list, node, table;
    graph.put(48, list.at());
    graph.put(56, list.at() + 8);
    list.put(0, node.at());
    node.put(0, table.at());
    table.put(24, kMain + 0xbbdc30);
    own::Sight s;
    using sight::Result;
    const auto scan = [&] { return sight::checked([&](Reader& r) { return sight::read(r, graph.at(), s); }); };
    CHECK(scan() == Result::Absent);
    node.put(84, uint8_t{3});
    CHECK(scan() == Result::Owner);
    graph.put(56, list.at() + 16);
    list.put(8, node.at());
    CHECK(scan() == Result::Duplicate);
    graph.put(56, list.at() + 15);
    CHECK(scan() == Result::Graph);
}

NXTEST(field) {
    Local local;
    Object node, task, texture;
    for (unsigned at : {96, 112, 120, 1264, 1272}) node.put(at, texture.at());
    node.put(176, 0.8f);
    node.put(180, -14.0f);
    node.put(184, 15.9f);
    node.put(188, 5.0f);
    node.put(196 + 1023, uint8_t{255});
    node.put(1244, -1.0f);
    task.put(568, texture.at());
    task.put(576, 301u);
    texture.put(0, texture.at());
    texture.put(8, nvn::be::kGuestMagic);
    texture.put(12, static_cast<uint32_t>(nvn::be::Texture::kKind));
    own::Sight s;
    const auto read = [&] {
        Reader r;
        return sight::field(r, node.at(), task.at(), s);
    };
    using sight::Result;
    REQUIRE(read() == Result::Ready);
    CHECK_EQ(s.covered.back(), 255);
    CHECK_EQ(s.cell, 5.0f);
    CHECK_EQ(s.weight, 0.75f);
    CHECK(s.mask);
    task.put(560, uint8_t{1});
    REQUIRE(read() == Result::Ready);
    CHECK(!s.reset);   // stale flag from the last draw
    task.put(561, uint8_t{1});
    REQUIRE(read() == Result::Ready);
    CHECK(s.reset);
    node.put(1240, uint8_t{1});
    CHECK(read() == Result::Field);
    node.put(1244, 0.3f);
    REQUIRE(read() == Result::Ready);
    CHECK_EQ(s.weight, 0.3f);
    CHECK(!s.reset);
    task.put(576, 0u);
    CHECK(read() == Result::Pattern);
    node.put(188, 0.0f);
    CHECK(read() == Result::Field);
    node.put(120, Addr{0});
    CHECK(read() == Result::Graph);
}

NXTEST(history) {
    own::Sight view;
    view.battle = std::make_shared<own::SightBattle>();
    view.owner = 42;
    view.weight = 0.75f;
    view.cell = 5;
    view.center[0] = view.center[1] = 80;
    own::SightHistory history;
    own::SightHistory::Expanded image;
    const auto flat = [&](float expected) {
        return std::ranges::all_of(image, [expected](float f) { return f == expected; });
    };
    history.update(view, 1, image);
    CHECK(flat(0));
    view.covered.fill(255);
    history.update(view, 2, image);
    CHECK(flat(0.75f));
    view.reset = true;
    history.update(view, 3, image);
    CHECK(flat(1));
    view.reset = false;
    view.covered[25 * 32 + 12] = 0;
    CHECK(!view.hidden(62.5f, 127.5f));
    CHECK(view.hidden(127.5f, 62.5f));
    history.update(view, 4, image);
    for (unsigned y : {50u, 51u})
        for (unsigned x : {24u, 25u}) CHECK_EQ(image[y * 64 + x], 0.25f);
    CHECK_EQ(image[50 * 64 + 23], 1.0f);
    CHECK_EQ(image[52 * 64 + 24], 1.0f);
    CHECK_EQ(image[24 * 64 + 50], 1.0f);
    view.reset = true;
    history.update(view, 5, image);
    CHECK_EQ(image[51 * 64 + 25], 0.0f);
    view.reset = false;
    view.covered.fill(0);
    history.update(view, 7, image);
    CHECK(flat(0));                              // missed a frame
    view.covered.fill(255);
    // The game changes in a quarter of a second, by the share of it that is over. At 60 pictures a second that is a fifteenth for each.
    view.alternate = true;
    view.weight = 1 / 15.0f;
    history.update(view, 8, image);
    CHECK(flat(1 / 15.0f));
    view.weight = 0.5f;
    history.update(view, 14, image);             // six and a half later, with nothing drawn between
    CHECK(flat(0.5f));
    view.alternate = false;
    view.restore = true;
    history.update(view, 15, image);
    CHECK(flat(0.75f));
    view.battle = std::make_shared<own::SightBattle>();
    history.update(view, 16, image);
    CHECK(flat(1));
    view.covered.fill(0);
    view.center[0] += view.cell;
    history.update(view, 17, image);
    CHECK(flat(0));   // the old bytes belong to different squares
    view.covered.fill(255);
    history.clear();
    history.update(view, 18, image);
    CHECK(flat(1));   // the previous commands were discarded
}

NXTEST(cover_sources) {
    using sight::Result;
    CHECK(sight::check_sources(1, 0, 40, 50) == Result::Ready);
    CHECK(sight::check_sources(1, 40, 40, 50) == Result::Ready);
    CHECK(sight::check_sources(1, 50, 40, 50) == Result::Ready);
    CHECK(sight::check_sources(1, 60, 40, 50) == Result::Mask);
    CHECK(sight::check_sources(0, 40, 40, 50) == Result::Views);
    CHECK(sight::check_sources(2, 40, 40, 50) == Result::Views);
    own::FrameScene picture;
    CHECK(!sight::matches(17, nullptr));
    CHECK(!sight::matches(17, &picture));    // a held picture cannot stand for a live cover
    auto world = std::make_shared<own::Scene>();
    picture.world = world;
    CHECK(!sight::matches(17, &picture));
    auto view = std::make_shared<own::Sight>();
    world->sight = view;
    view->node = 17;
    CHECK(!sight::matches(17, &picture));
    view->battle = std::make_shared<own::SightBattle>();
    CHECK(!sight::matches(18, &picture));
    CHECK(sight::matches(17, &picture));
    picture.held = true;
    CHECK(!sight::matches(17, &picture));    // even if a held scene still carries its old field
    picture.held = false;
    view->battle->refused = true;
    CHECK(!sight::matches(17, &picture));
}

NXTEST(battle_fallback) {
    sight::Battles state;
    const auto first = state.find(77, true);
    first->refused = true;
    CHECK(state.find(77, false)->refused.load());
    CHECK(state.find(77, true)->refused.load());
    CHECK(!state.find(78, true)->refused.load());
    CHECK(first->refused.load());   // recordings still in flight
    CHECK(!state.find(0, false));
    CHECK(!state.find(77, true)->refused.load());
    const auto unknown = state.find(0, true);
    unknown->refused = true;
    CHECK(state.find(0, true)->refused.load());
    CHECK(!state.find(0, false));   // confirmed outside battle
    CHECK(!state.find(0, true)->refused.load());
    state.find(0, true)->refused = true;
    const auto later = state.find(79, false);
    REQUIRE(later);
    CHECK(later->refused.load());
    CHECK(!state.find(80, true)->refused.load());
    state.find(81, true)->refused = true;
    CHECK(!state.find(0, false));   // a graph without 3D also observes the exit
    CHECK(!state.find(81, true)->refused.load());   // address reused
    state.find(81, true)->refused = true;
    CHECK(state.missing(9)->refused.load());
    CHECK(state.missing(9)->refused.load());
    CHECK(state.missing(10)->refused.load());
    CHECK(state.find(81, false)->refused.load());
    CHECK(state.missing(11));
    CHECK(state.missing(12));
    CHECK(!state.missing(13));
    CHECK(!state.find(81, true)->refused.load());
}

NXTEST(first_pattern) {
    auto state = std::make_shared<own::SightBattle>();
    const own::SightBattle::Clock::time_point start{};
    CHECK(state->retry_loading(30, start));
    CHECK(state->retry_loading(30, start + std::chrono::milliseconds(20)));
    CHECK_EQ(state->misses(), 1u);
    CHECK(state->retry_loading(31, start + std::chrono::milliseconds(1999)));
    CHECK_EQ(state->misses(), 2u);
    CHECK(state->retry_loading(32, start + std::chrono::seconds(2)));
    CHECK(!state->retry_loading(33, start + std::chrono::seconds(2)));
    CHECK(!state->retry_loading(33, start + std::chrono::seconds(2)));
    state = std::make_shared<own::SightBattle>();
    CHECK(state->retry_loading(1, start));
    CHECK(state->retry_loading(2, start + std::chrono::seconds(30)));
    CHECK(state->retry_loading(1, start + std::chrono::seconds(31))); // replay arrives late
    CHECK_EQ(state->misses(), 2u);
    state = std::make_shared<own::SightBattle>();
    CHECK(!sight::refuse(state, sight::Result::Views));
    CHECK(!state->refused.load());
    CHECK(!sight::refuse(state, sight::Result::Mask));
    CHECK(state->refused.load());
    state = std::make_shared<own::SightBattle>();
    state->placed = true;
    CHECK(!sight::refuse(state, sight::Result::Pattern));
    CHECK(state->refused.load());
}

NXTEST(loading_and_lost_views) {
    using State = own::SightBattle;
    const State::Clock::time_point start{};
    auto state = std::make_shared<State>();
    own::FrameScene empty;
    empty.empty = true;
    for (unsigned i = 0; i < 600; ++i) CHECK(!sight::place(17, &empty, state));
    CHECK_EQ(state->misses(), 0u);
    own::FrameScene lost;
    lost.lost = std::make_shared<own::Scene>();
    for (unsigned i = 0; i < 4; ++i) CHECK(!sight::place(17, &lost, state));
    CHECK(state->retry_loading(600, start + std::chrono::seconds(10)));
    CHECK(state->retry_loading(601, start + std::chrono::seconds(11)));
    CHECK(state->retry_loading(602, start + std::chrono::seconds(12)));
    own::FrameScene picture;
    auto world = std::make_shared<own::Scene>();
    auto view = std::make_shared<own::Sight>();
    view->node = 17;
    view->battle = state;
    world->sight = view;
    picture.world = world;
    CHECK(!sight::place(17, &picture, state));   // a world without any draws
    CHECK(!state->placed.load());
    world->draws.emplace_back();
    CHECK(sight::place(17, &picture, state));
    CHECK(state->placed.load());
    CHECK(state->retry_loading(603, start + std::chrono::seconds(13), State::Side::Replay));
    CHECK_EQ(state->misses(State::Side::Replay), 1u);
    CHECK_EQ(state->misses(), 3u);
    state->shown = true;
    // An empty world after a handoff must never issue a replacement Place.
    world->draws.clear();
    CHECK(!sight::place(17, &picture, state));
    CHECK(!state->refused.load());
    world->draws.emplace_back();
    CHECK(sight::place(17, &picture, state));
    CHECK(!sight::place(17, &lost, state));
    CHECK(sight::place(17, &picture, state));
    CHECK(!sight::place(17, &lost, state));
    CHECK(!sight::place(17, &lost, state));
    CHECK(!sight::place(17, nullptr, state));   // an empty collect breaks the run of lost reads
    CHECK(!sight::place(17, &lost, state));
    CHECK(!state->refused.load());
    CHECK(!sight::place(17, &lost, state));
    CHECK(!sight::place(17, &lost, state));
    CHECK(state->refused.load());
    CHECK(!sight::place(17, &picture, state));

    state = view->battle = std::make_shared<State>();
    CHECK(!sight::place(18, &picture, state));
    CHECK(state->refused.load());
}

NXTEST(battle_while_showing_game) {
    auto old = sight::battles.find(77, true);
    old->refused = true;
    sight::forget_battle();
    auto next = sight::battles.find(77, true);
    CHECK(next != old && !next->refused.load());
    CHECK(old->refused.load());   // commands already in flight
    sight::forget_battle();
}

NXTEST(cover_read_failed) {
    Local local;
    using sight::Result;
    CHECK(sight::checked([](Reader&) -> Result { throw std::bad_alloc(); }) == Result::Unread);
    for (bool placed : {false, true}) {
        sight::forget_battle();
        auto state = sight::battles.find(77, true);
        state->placed = placed;
        auto world = std::make_shared<own::Scene>();
        world->draws.emplace_back();
        auto view = std::make_shared<own::Sight>();
        view->battle = state;
        view->node = 17;
        world->sight = view;
        own::FrameScene picture;
        picture.world = world;
        CHECK(!sight::check_node(1, state));
        CHECK_EQ(state->consecutive_lost.load(), placed ? 1u : 0u);
        CHECK(sight::place(17, &picture, state));
        CHECK_EQ(state->consecutive_lost.load(), 0u);

        state->placed = placed;
        own::Scene unread;
        CHECK(!sight::capture(1, unread, nullptr));
        CHECK(!unread.sight);
        CHECK_EQ(state->consecutive_lost.load(), 0u);
        own::FrameScene lost;
        lost.lost = world;
        CHECK(!sight::place(17, &lost, state));
        CHECK(sight::place(17, &picture, state));
        CHECK(!sight::check_node(1, state));
        CHECK(!sight::check_node(1, state));
        CHECK(!state->refused.load());
        CHECK(!sight::check_node(1, state));
        CHECK(state->refused.load());
    }
    sight::forget_battle();
    for (Result why : {Result::Owner, Result::Graph, Result::Mask, Result::Field, Result::Pattern}) {
        auto state = std::make_shared<own::SightBattle>();
        CHECK(!sight::unavailable(state, why, false));
        CHECK_EQ(state->misses(), 0u);
        CHECK(!sight::unavailable(state, why, true));
        CHECK_EQ(state->misses(), 1u);
        CHECK(!state->refused.load());
        state->placed = true;
        CHECK(!sight::unavailable(state, why, true));
        CHECK(state->refused.load());
    }
}

NXTEST(cover_load_before_handoff) {
    Local local;
    using sight::Result;
    Object owner, task, node, texture;
    owner.put(0, node.at());
    task.put(0, node.at());
    owner.put(144, task.at());
    task.put(576, 301u);
    for (unsigned at : {96, 120, 1264, 1272}) node.put(at, texture.at());
    node.put(176, 0.8f);
    node.put(180, -14.0f);
    node.put(184, 15.9f);
    node.put(188, 5.0f);
    texture.put(0, texture.at());
    texture.put(8, nvn::be::kGuestMagic);
    texture.put(12, static_cast<uint32_t>(nvn::be::Texture::kKind));
    auto view = std::make_shared<own::Sight>();
    const auto read = [&] {
        return sight::checked([&](Reader& r) { return sight::task_field(r, node.at(), owner.at(), *view); });
    };
    auto state = std::make_shared<own::SightBattle>();
    const auto wait = [&](Result expected) {
        for (unsigned frame = 0; frame < 600; ++frame) {
            const auto result = read();
            REQUIRE(result == expected);
            CHECK(!sight::unavailable(state, result, false));
        }
        CHECK_EQ(state->misses(), 0u);
        CHECK_EQ(state->consecutive_lost.load(), 0u);
        CHECK(!state->refused.load());
    };
    wait(Result::Pattern);
    task.put(568, texture.at());
    owner.put(144, Addr{0});
    wait(Result::Owner);
    owner.put(144, task.at());
    const auto usual = snapshot_span;
    snapshot_span = [](Addr, uint64_t) { return false; };
    wait(Result::Unread);
    snapshot_span = usual;
    REQUIRE(read() == Result::Ready);
    own::FrameScene scene;
    auto world = std::make_shared<own::Scene>();
    world->draws.emplace_back();
    view->battle = state;
    world->sight = view;
    scene.world = world;
    CHECK(sight::place(node.at(), &scene, state));
    task.put(568, Addr{0});
    REQUIRE(read() == Result::Pattern);
    CHECK(!sight::unavailable(state, read(), false));
    CHECK(state->refused.load());
}
