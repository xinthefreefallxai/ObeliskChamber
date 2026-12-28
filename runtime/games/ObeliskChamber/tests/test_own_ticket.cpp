// SPDX-License-Identifier: GPL-3.0-or-later
// What the reading thread gets of the game's stack, and a read there of memory that is gone.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <algorithm>
#include <cstdlib>
#include <functional>
#include <memory>
#include <new>
#include <string_view>
#include <utility>

#include "ObeliskChamber_own_ticket.h"
#include "marked_view.h"
#include "nvn_core.h"
#include "nvn_own.h"
#include "nxrt/config.h"
#include "nxrt/log.h"
#include "gfx/out_of_memory.h"
#include "test_framework.h"
NXTEST_GROUP(gfx_own_ticket)

using namespace nxrt;
using namespace nxrt::games::ObeliskChamber::own_read;

namespace {
Addr address(const void* p) { return reinterpret_cast<Addr>(p); }
constexpr uint32_t kTask = 0x100, kArgument = 0x278;     // where they lie on this stack
constexpr Addr kInputs = 0x2222000;
struct Stack {
    alignas(16) std::array<Addr, 1024> words = {};
    ::Ctx c = {};
    Stack() {
        for (size_t i = 0; i < words.size(); ++i) words[i] = 0x1000 + i;
        link(kArgument);
        c.x[31] = address(words.data());
        c.x[20] = c.x[31] + kTask;
        c.x[21] = kInputs;
        words[(kTask + Ticket::kTaskInputs) / 8] = kInputs;
        words[(kTask + Ticket::kTaskInputs) / 8 + 1] = kInputs + Ticket::kInputsNext;
    }
    void link(uint32_t argument) {
        words[kArgumentSlot / 8] = words[(kTask + Ticket::kTaskArgument) / 8] = address(words.data()) + argument;
    }
};
}  // namespace

NXTEST(the_stack_goes_on) {
    auto s = std::make_unique<Stack>();
    const auto t = std::make_unique<Ticket>();
    REQUIRE(t->fill(s->c));
    s->words.fill(~0ull);                    // the pass has returned and its stack is used again
    s->c = {};
    Reader r;
    CHECK_EQ(t->c.x[21], kInputs);
    CHECK_EQ(t->c.x[20] - t->c.x[31], Addr{kTask});
    const Addr argument = r.ptr(t->c.x[31], kArgumentSlot);
    CHECK_EQ(argument, t->c.x[31] + kArgument);
    CHECK_EQ(r.ptr(t->c.x[20], Ticket::kTaskArgument), argument);
    for (uint32_t at = 0; at < kArgument + Ticket::kArgumentBytes; at += 8)
        if (at != kArgumentSlot && at != kTask + Ticket::kTaskArgument && at != kTask + Ticket::kTaskInputs && at != kTask + Ticket::kTaskInputs + 8) CHECK_EQ(r.ptr(t->c.x[31], at), 0x1000ull + at / 8);
    CHECK_EQ(r.ptr(t->c.x[31], kArgument + Ticket::kArgumentBytes), 0ull);   // nothing that is not needed
    CHECK(r.ok);
}

NXTEST(another_stack_is_not_taken) {
    const auto taken = [](const std::function<void(Stack&)>& change) {
        auto s = std::make_unique<Stack>();
        change(*s);
        return std::make_unique<Ticket>()->fill(s->c);
    };
    constexpr uint32_t kMost = Ticket::kMostStack - Ticket::kArgumentBytes;
    CHECK(taken([](Stack&) {}));
    CHECK(taken([](Stack& s) { s.link(kMost); }));
    CHECK(!taken([](Stack& s) { s.link(kMost + 8); }));
    CHECK(!taken([](Stack& s) { s.link(kArgument + 4); }));
    CHECK(!taken([](Stack& s) { s.link(kTask + Ticket::kTaskArgument); }));            // over the link itself
    CHECK(!taken([](Stack& s) { s.words[(kTask + Ticket::kTaskArgument) / 8] += 8; }));
    CHECK(!taken([](Stack& s) { s.words[(kTask + Ticket::kTaskInputs) / 8] += 8; }));    // another pass's task
    CHECK(!taken([](Stack& s) { s.words[(kTask + Ticket::kTaskInputs) / 8 + 1] += 8; }));
    CHECK(!taken([](Stack& s) { s.c.x[21] += 8; }));
    // Numbers near the end of what a number can be.
    CHECK(!taken([](Stack& s) { s.link(static_cast<uint32_t>(0) - 8); }));
    CHECK(!taken([](Stack& s) { s.words[kArgumentSlot / 8] = s.words[(kTask + Ticket::kTaskArgument) / 8] = ~Addr{7}; }));
    CHECK(!taken([](Stack& s) { s.words[kArgumentSlot / 8] = s.words[(kTask + Ticket::kTaskArgument) / 8] = s.c.x[31] - 8; }));
    CHECK(!taken([](Stack& s) { s.c.x[20] = ~Addr{7}; }));
    CHECK(!taken([](Stack& s) { s.c.x[20] = s.c.x[31] - 8; }));
    CHECK(!taken([](Stack& s) { s.words[kArgumentSlot / 8] += 8; }));                  // the two links do not agree
    CHECK(!taken([](Stack& s) { s.words[kArgumentSlot / 8] = 0; }));
    CHECK(!taken([](Stack& s) { s.c.x[31] = 0; }));
    CHECK(!taken([](Stack& s) { s.c.x[20] = 0; }));
    CHECK(!taken([](Stack& s) { s.c.x[20] = s.c.x[31] + Ticket::kTaskGraph - 8; }));
    CHECK(!taken([](Stack& s) { s.c.x[20] += 4; }));
}

// The pass's list stays undrawn: its caller goes on as after the function's own return.
NXTEST(the_depth_pass_is_left_as_by_its_own_return) {
    struct Pass {
        std::array<Addr, 32> stack = {};
        ::Ctx c = {};
        Pass() {
            for (uint32_t i = 0; i < 31; ++i) c.x[i] = 0x500 + i;
            const Addr low = c.x[31] = address(stack.data());
            c.x[29] = low + 0x30;
            const Addr saved[] = {low + 0x80, kMain + 0xbaf200, 0x22, 0x21, 0x20, 0x19};
            std::copy(std::begin(saved), std::end(saved), stack.begin() + 6);
        }
    };
    Pass p;
    const Pass before = p;
    const Addr low = address(p.stack.data());
    REQUIRE(leave_depth_pass(p.c));
    CHECK_EQ(p.c.x[0], 0ull);
    for (const uint32_t i : {19u, 20u, 21u, 22u}) CHECK_EQ(p.c.x[i], Addr{i / 10 * 16 + i % 10});
    CHECK_EQ(p.c.x[29], low + 0x80);
    CHECK_EQ(p.c.x[30], kMain + 0xbaf200);
    CHECK_EQ(p.c.x[31], low + 0x60);
    for (const uint32_t i : {1u, 8u, 18u, 23u, 28u}) CHECK_EQ(p.c.x[i], before.c.x[i]);
    CHECK(p.stack == before.stack);

    const auto stays = [](const std::function<void(Pass&)>& change) {
        Pass q;
        change(q);
        const auto was = std::to_array(q.c.x);
        return !leave_depth_pass(q.c) && was == std::to_array(q.c.x);
    };
    CHECK(!stays([](Pass&) {}));
    CHECK(stays([](Pass& q) { q.stack[7] = kMain + 0xbb5600; }));
    using namespace nxrt::games::ObeliskChamber;
    const Own* old = g_build.own;
    g_build.own = own_table("BDE67CF40E0FE77113188F3AA9D01DD545C6B536", kMain);
    CHECK(stays([](Pass&) {}));
    Pass next;
    next.stack[7] = kMain + 0xbb5600;
    CHECK(leave_depth_pass(next.c));
    CHECK_EQ(next.c.x[30], kMain + 0xbb5600);
    g_build.own = old;
    CHECK(stays([](Pass& q) { q.c.x[29] += 16; }));
    CHECK(stays([](Pass& q) { q.c.x[31] += 16; }));
    CHECK(stays([](Pass& q) { q.stack[6] += 16; }));
    CHECK(stays([](Pass& q) { q.stack[7] += 4; }));                                    // somebody else called it
    CHECK(stays([](Pass& q) { q.c.x[31] = 0; }));
    CHECK(stays([](Pass& q) { q.c.x[31] = ~Addr{15}; q.c.x[29] = 0x20; }));
}

// What lies further up on the stack is not in the copy, and gone when it is read.
NXTEST(links_to_the_callers_stack) {
    const auto taken = [](uint32_t word, uint32_t to) {
        auto s = std::make_unique<Stack>();
        s->words[word / 8] = s->c.x[31] + to;
        return std::make_unique<Ticket>()->fill(s->c);
    };
    for (const uint32_t to : {8u, 0x1000u, uint32_t{Ticket::kCallers} - 8}) {
        CHECK(!taken(kTask - Ticket::kTaskGraph, to));
        CHECK(!taken(kTask + Ticket::kTaskList, to));
        CHECK(!taken(kArgument + 24, to));
        CHECK(!taken(kArgument + 32, to));
        for (const uint32_t at : Ticket::kArgumentLinks) CHECK(!taken(kArgument + at, to));
    }
    CHECK(taken(kTask + Ticket::kTaskList, Ticket::kCallers));
    // Where the stack is known to end, all of it up to there counts and nothing behind it.
    for (const uint32_t end : {0x2000u, 0x100000u})
        for (const int before : {8, 0}) {
            auto k = std::make_unique<Stack>();
            k->words[(kTask + Ticket::kTaskList) / 8] = k->c.x[31] + end - before;
            CHECK_EQ(std::make_unique<Ticket>()->fill(k->c, k->c.x[31] + end), !before);
        }
    // What is copied ends where the stack does, or before. Another stack's end is no end of this one.
    auto top = std::make_unique<Stack>();
    const Addr low = top->c.x[31];
    constexpr Addr kBytes = kArgument + Ticket::kArgumentBytes;
    const auto t = std::make_unique<Ticket>();
    CHECK(t->fill(top->c, low + kBytes));
    for (const Addr end : {low + kBytes - 8, low + 8, low, low - 0x1000, Addr{8}}) CHECK(!t->fill(top->c, end));
    CHECK(taken(kTask + 16, 8));             // no reader follows this one
    auto s = std::make_unique<Stack>();
    s->c.x[21] = s->words[(kTask + Ticket::kTaskInputs) / 8] = s->c.x[31] + 0x800;
    s->words[(kTask + Ticket::kTaskInputs) / 8 + 1] = s->c.x[21] + Ticket::kInputsNext;
    CHECK(!std::make_unique<Ticket>()->fill(s->c));
}

namespace {
// An address where the game's memory could be, and is not: a read of it is cut short.
Addr nothing_there() {
    MEMORY_BASIC_INFORMATION info = {};
    Addr at = mem::kAliasBase;
    while (VirtualQuery(reinterpret_cast<const void*>(at), &info, sizeof info) && info.State != MEM_FREE) at = address(info.BaseAddress) + info.RegionSize;
    return info.State == MEM_FREE && at < mem::kKernelBase ? at : 0;
}
}  // namespace

// The marks of the view cannot be read: there is no scene without them, and since nobody knows whether the camera was cut, the next picture starts anew.
NXTEST(a_read_that_is_cut_short_loses_the_scene) {
    const Addr gone = nothing_there();
    REQUIRE(gone);
    const auto usual = std::exchange(snapshot_span, [](Addr, uint64_t) { return true; });
    auto s = std::make_unique<Stack>();
    s->words[kArgumentSlot / 8] = gone;
    s->c.x[20] = s->c.x[21] = gone;
    own::FrameScene got, *before = own::scene_of_graph(&got);
    const uint32_t n = faults(), shot = own_shot();
    own_read_frame(s->c, {});
    CHECK(faults() > n && own_shot() != shot);
    CHECK(!got.world && !got.empty);
    CHECK(got.lost && got.lost->cut && !got.lost->view_id);   // so nothing stands in for it
    own::FrameScene later;
    own::scene_of_graph(&later);
    auto world = std::make_shared<own::Scene>();
    world->draws.resize(1);
    world->view_id = 0x1234;
    own::publish(world);
    own::scene_of_graph(before);
    CHECK(own::marks_waiting(later).cut);
    own::marks_drawn(later);
    CHECK(!own::marks_waiting(later).any());
    snapshot_span = usual;
}

// "Another camera" in every frame, from the game's memory: the graph's start and the reading say the same of it, and where it leaps both say so at once.
NXTEST(a_camera_that_always_says_it_is_another) {
    MarkedView v;
    uint32_t frame = own::frame_number();                  // the one that the graph's start counts with, so all of it lies in the frames up to this one
    const auto is = [&](bool cut, bool goes) {
        CHECK(v.start().view == v.id() && v.start().anew == cut);
        for (int twice = 0; twice < 2; ++twice) {
            const uint32_t shot = own_shot();
            const auto got = v.read(frame, twice);         // also where the rest is not read
            CHECK(got->lost && !got->world);
            CHECK((own_shot() != shot) == cut);
            if (got->lost) CHECK(got->lost->view_id == v.id() && got->lost->cut == cut && !got->lost->anew && got->lost->unblurred == goes);
        }
        CHECK(v.start().anew == cut);
        own::frame_asked();
        ++frame;
    };
    is(false, false);
    v.said = true;
    is(true, false);
    for (int i = 0; i < 5; ++i) {
        v.eye[0] += 0.2f;
        v.turn += 0.05f;
        is(false, true);
    }
    v.eye[2] -= 10;
    is(true, false);
    is(false, true);
    v.roll += 0.5f;
    is(true, false);
    v.zoom *= 2;
    is(true, false);
    is(false, true);
    v.camera_there = false;
    is(true, false);
    v.camera_there = true;
    is(true, false);
    is(false, true);
    own::frame_asked();                                    // a frame that nobody read
    ++frame;
    is(true, false);
    is(false, true);
    v.said = false;
    v.eye[2] += 10;
    is(false, false);
}

// The view is found, and then what says whether the camera was cut is refused, without anything being cut short: that is no "it was not".
NXTEST(a_cut_that_nobody_could_read) {
    constexpr Addr kRefused = 0x5550000;
    alignas(16) static std::array<Addr, 0x600 / 8> argument, frame, ring, inputs, owner;
    static std::array<Addr, 0x300 / 8> view;
    auto s = std::make_unique<Stack>();
    s->words[kArgumentSlot / 8] = address(argument.data());
    argument[16 / 8] = address(view.data()) + 0x528;
    view[0x288 / 8] = address(ring.data());               // the owner of the camera's block, which lies 40 bytes into it
    owner[40 / 8] = address(ring.data()) + 40;
    inputs[0] = address(owner.data());
    s->c.x[21] = address(inputs.data());
    s->c.x[20] = kRefused;                                // there is no scene, so only the marks come out
    const auto usual = std::exchange(snapshot_span, [](Addr at, uint64_t) { return at < kRefused || at >= kRefused + 0x1000; });
    own::FrameScene got, *before = own::scene_of_graph(&got);
    const auto read = [&](Addr says) {
        view[0x18 / 8] = says;
        got = {};
        const uint32_t n = faults();
        own_read_frame(s->c, {});
        CHECK_EQ(faults(), n);
        CHECK(got.lost && !got.world);
        return got.lost ? *got.lost : own::Scene();
    };
    own::Scene marks = read(address(frame.data()));
    CHECK(marks.view_id == address(view.data()) && !marks.cut);
    frame[0x140 / 8] = 1;
    marks = read(address(frame.data()));
    CHECK(marks.view_id == address(view.data()) && marks.cut);
    for (const Addr says : {kRefused, Addr{0}}) {
        marks = read(says);
        CHECK(!marks.view_id && marks.cut);
    }
    // The cut is told to the next picture that is drawn, and is over then.
    own::FrameScene later;
    own::scene_of_graph(&later);
    auto world = std::make_shared<own::Scene>();
    world->draws.resize(1);
    own::publish(world);
    own::scene_of_graph(before);
    CHECK(own::marks_waiting(later).cut);
    own::marks_drawn(later);
    CHECK(!own::marks_waiting(later).any());
    snapshot_span = usual;
}

// With the effects part left out nobody looks for its settings, so what is wrong there loses no scene. What else is read at the graph's start still counts.
NXTEST(no_settings_without_their_part) {
    const Addr gone = nothing_there();
    REQUIRE(gone);
    const auto usual = std::exchange(snapshot_span, [](Addr, uint64_t) { return true; });
    config_set("gfx", "own_renderer", "true");
    for (const bool on : {true, false}) {
        config_set("gfx", "own_renderer_parts", on ? "world,effects" : "world");
        own::configure();
        const uint32_t n = faults();
        auto of_start = std::make_unique<Stack>();
        of_start->words[(kTask - Ticket::kTaskGraph) / 8] = gone;
        if (!on) CHECK(own_given(of_start->c).cut_short);   // the start above was, when the part was still on
        own_read_effects(gone, gone);        // a graph's start
        CHECK_EQ(faults() > n, on);
        const Given g = own_given(of_start->c);
        CHECK_EQ(g.cut_short, on);
        CHECK(!g.effects);
    }
    config_set("gfx", "own_renderer_parts", "all");
    config_set("gfx", "own_renderer", "false");
    own::configure();
    snapshot_span = usual;
}

namespace {
// One thing in front of the camera and the light on it, as the game lays them out: the least of which the readers make a scene.
struct Place {
    static constexpr uint32_t kBeforeInputs = 88;        // the pass's node begins there
    alignas(16) std::array<uint8_t, 8192> bytes = {};
    size_t used = 0;
    Stack stack;
    uint8_t* table = nullptr;                // the page with the game's list of kinds of triangles
    Addr things = 0, frame = 0;              // the list with the thing, and what the game says of the view's picture
    Addr inputs = 0, sun = 0, graph = 0;     // of the pass, what holds the light's block, and the graph with the sun's pass once there is one
    template<class T> Addr put(Addr at, uint32_t offset, const T& v) {
        std::memcpy(reinterpret_cast<void*>(at + offset), &v, sizeof v);
        return at;
    }
    Addr room(size_t n) { return address(bytes.data()) + std::exchange(used, used + (n + 15) / 16 * 16); }
    Addr buffer(Addr of, uint64_t size) { return put(room(sizeof(nvn::be::BufferData)), 0, nvn::be::BufferData{of, size, 0, nvn::be::BufferData::kMagic}); }
    Addr ring(Addr block, uint64_t size) {
        const Addr r = room(1536) + 64;      // the camera's owner lies around its ring
        return put(r, 24, std::array<uint64_t, 2>{block, size});
    }
    // light: where the block with the sun begins.
    explicit Place(Addr light) {
        constexpr Addr kModes = mem::kMainBase + 0x1b6c59c, kPage = kModes & ~Addr{65535};
        table = static_cast<uint8_t*>(VirtualAlloc(reinterpret_cast<void*>(kPage), 65536, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
        if (!table) return;
        put(kModes, 0, uint32_t{NVN_DRAW_PRIMITIVE_TRIANGLES});
        const Addr points = room(36), indices = room(64), numbers = room(256);
        const Addr part = room(56), asset = room(96), data = room(48), rings = room(72), shape = room(112), renderer = room(80), renderers = room(8), model = room(592);
        put(part, 0, put(room(8), 0, std::array<uint32_t, 2>{0, 3}));
        put(part, 16, put(room(16), 8, buffer(indices, 64)));
        put(part, 40, uint32_t{1});          // two bytes an index
        put(part, 52, uint16_t{1});
        put(asset, 24, part);
        put(asset, 91, uint8_t{1});
        put(rings, 8, buffer(numbers, 256));
        put(data, 0, asset);
        put(data, 8, uint8_t{1});
        put(data, 32, rings);
        put(shape, 8, data);
        put(shape, 72, put(room(4), 0, uint32_t{NVN_FORMAT_RGB32F}));
        put(shape, 80, put(room(8), 0, std::array<uint32_t, 2>{12, 0}));
        put(shape, 88, uint16_t{0x101});
        const Addr stream = put(room(16), 0, std::array<uint64_t, 2>{points, 36});
        put(renderer, 0, shape);
        put(renderer, 56, std::array<Addr, 2>{stream, stream + 16});
        put(model, 576, put(renderers, 0, renderer));
        const Addr callback = put(room(32), 0, mem::kMainBase + 0x1ffdda8), row = put(room(80), 32, callback);
        put(callback, 8, model);
        const Addr list = room(80), rows = put(room(8), 0, row);
        put(things = list, 24, std::array<Addr, 2>{rows, rows + 8});
        const Addr block = ring(room(0x1d0), 0x1d0), camera = put(room(48), 40, block);
        sun = put(put(room(48), 0, mem::kMainBase + 0x2008808), 40, ring(light, 0x130));
        inputs = put(room(kBeforeInputs + 128) + kBeforeInputs, 0, std::array<Addr, 2>{camera, sun});
        auto* task = stack.words.data() + kTask / 8;
        task[0] = 1920 | uint64_t{1080} << 32;
        task[1] = list;
        task[2] = 0;
        stack.c.x[21] = task[Ticket::kTaskInputs / 8] = inputs;
        task[Ticket::kTaskInputs / 8 + 1] = inputs + Ticket::kInputsNext;
        stack.words[(kArgument + 16) / 8] = put(put(room(0x300), 0x18, frame = room(0x148)), 0x288, block - 40) + 0x528;   // the view that owns that camera, without a cut
    }
    // The graph gets the sun's pass, with a list for its one map: a row that cannot be read.
    void sun_with_an_unreadable_row(bool there) {
        Addr& of_task = stack.words[(kTask - Ticket::kTaskGraph) / 8];
        if (!there) return void(of_task = 0);
        if (graph) return void(of_task = graph);
        const Addr row = room(80), rows = put(room(8), 0, row), list = put(room(80), 24, std::array<Addr, 2>{rows, rows + 8});
        const Addr owner = put(put(room(144), 40, things), 56, put(room(16), 0, list)), node = room(312), nodes = put(room(8), 0, node);
        graph = room(64);
        put(inputs - kBeforeInputs, 0, mem::kMainBase + 0x2007fa0);
        put(node, 0, mem::kMainBase + 0x200bc30);
        put(node, 84, uint8_t{1});
        put(node, 168, uint32_t{1});
        put(node, 272, std::array<Addr, 2>{mem::kMainBase + 0x200bba0, owner});
        put(node, 304, node + 272);
        put(graph, 48, std::array<Addr, 2>{nodes, nodes + 8});
        of_task = graph;
    }
    // After the thing there is a row in the camera's list that cannot be read.
    void an_unreadable_row(bool there) {
        const Addr one = std::exchange(alone, 0) ? alone_rows : *reinterpret_cast<const Addr*>(things + 24);
        if (there) {
            alone = alone_rows = one;
            const Addr two = put(room(16), 0, std::array<Addr, 2>{*reinterpret_cast<const Addr*>(one), 16});
            put(things, 24, std::array<Addr, 2>{two, two + 16});
        } else {
            put(things, 24, std::array<Addr, 2>{one, one + 8});
        }
    }
    Addr alone = 0, alone_rows = 0;
    ~Place() { if (table) VirtualFree(table, 0, MEM_RELEASE); }
};
Addr g_away = 0;                             // 64 KB that are gone although the check says that they are there
bool there(Addr at, uint64_t bytes) {
    for (Addr a : {at, at + bytes - 1}) {
        MEMORY_BASIC_INFORMATION info = {};
        if (a - g_away >= 65536 && !(VirtualQuery(reinterpret_cast<const void*>(a), &info, sizeof info) && info.State == MEM_COMMIT && info.Protect != PAGE_NOACCESS)) return false;
    }
    return true;
}
}  // namespace

// The things of the scene are read, and then the light is cut short: things without their light are not a scene.
NXTEST(a_later_reader_that_is_cut_short_loses_the_scene_too) {
    uint8_t* pages = nullptr;
    for (Addr at = mem::kAliasBase; !pages && at < mem::kAliasBase + 0x10000000; at += 65536)
        pages = static_cast<uint8_t*>(VirtualAlloc(reinterpret_cast<void*>(at), 131072, MEM_RESERVE, PAGE_READWRITE));
    REQUIRE(pages && VirtualAlloc(pages + 65536, 65536, MEM_COMMIT, PAGE_READWRITE));
    g_away = address(pages);
    const auto usual = std::exchange(snapshot_span, there);
    config_set("gfx", "own_renderer", "true");
    config_set("gfx", "own_renderer_parts", "world,lighting");
    own::configure();
    for (const bool gone : {false, true, false}) {
        // The clock and the wind, which the things need, lie further on in the same block: they can still be read.
        const auto place = std::make_unique<Place>(address(pages) + 65536 - (gone ? 40 : 0));
        REQUIRE(place->table);
        own::FrameScene got, *before = own::scene_of_graph(&got);
        const uint32_t n = faults();
        own_read_frame(place->stack.c, {});
        own::scene_of_graph(before);
        CHECK_EQ(faults() - n, uint32_t{gone});
        CHECK_EQ(got.world != nullptr, !gone);
        if (got.world) CHECK(got.world->draws.size() == 1 && got.light);
        if (gone) {                          // lost at its graph's start: nothing of it is looked at any more
            Given lost;
            lost.cut_short = true;
            before = own::scene_of_graph(&got);
            own_read_frame(place->stack.c, lost);
            own::scene_of_graph(before);
            CHECK_EQ(faults() - n, 1u);
            CHECK(!got.world && !got.empty);
            CHECK(got.lost && got.lost->view_id && !got.lost->cut);   // its marks were read: nothing is made up
        }
    }
    // There is no memory at one place or another: the game goes on, and the scene is there whole or not at all.
    const auto place = std::make_unique<Place>(address(pages) + 65536);
    REQUIRE(place->table);
    // The same when it was cut short at the start of its graph, before anything of this was read.
    for (const bool short_start : {true, false}) {
        Given given;
        given.cut_short = short_start;
        const auto apart = own_read_apart(place->stack.c, given);
        REQUIRE(apart);
        own::finish_readings(false);
        CHECK_EQ(apart->scene.world != nullptr, !short_start);
    }
    const auto whole = [](const own::FrameScene& s) { return s.world && s.world->draws.size() == 1 && s.light; };
    own_read_effects(place->stack.words[(kTask - Ticket::kTaskGraph) / 8], 0);   // its graph starts
    config_set("gfx", "own_reading_thread", "false");
    for (const char* mode : {"", "own_reading_check", "own_reading_thread", "apart"}) {
        const std::string name = mode;
        const bool apart = name == "apart";
        if (!name.empty() && !apart) config_set("gfx", mode, "true");
        own::configure();
        int cut = 0;
        for (int at = 0, right = 0; right < 3; ++at) {        // until nothing is missing any more
            REQUIRE(at < 1000);
            own::FrameScene got, *before = own::scene_of_graph(&got);
            std::shared_ptr<own::Reading> reading;
            const Given given = own_given(place->stack.c);
            test::t_until_no_memory = at;
            if (apart) reading = own_read_apart(place->stack.c, given);
            else own_read_depth(place->stack.c);
            const bool failed = test::t_until_no_memory < 0;
            test::t_until_no_memory = -1;
            own::scene_of_graph(before);
            own::finish_readings(false);
            if (reading) got = reading->scene;
            CHECK(whole(got) || (failed && !got.world));
            cut += !got.world;
            right = failed ? 0 : right + 1;
        }
        CHECK(cut >= 2);
        if (!name.empty() && !apart) config_set("gfx", mode, "false");
    }
    own::stop_readings();
    config_set("gfx", "own_renderer_parts", "all");
    config_set("gfx", "own_renderer", "false");
    own::configure();
    snapshot_span = usual;
    VirtualFree(pages, 0, MEM_RELEASE);
}

// A view with a sky and not one solid thing, read by the game's thread and by ours, up to the graph that shows it.
NXTEST(a_view_without_things_is_read) {
    alignas(16) static std::array<uint8_t, 65536> light = {};
    g_away = address(light.data());          // nothing is gone here
    const auto usual = std::exchange(snapshot_span, there);
    config_set("gfx", "own_renderer", "true");
    config_set("gfx", "own_renderer_parts", "world,lighting");
    config_set("gfx", "own_reading_thread", "true");
    own::configure();
    const auto place = std::make_unique<Place>(address(light.data()));
    REQUIRE(place->table);
    place->stack.words[(kArgument + 120) / 8] = 0;             // the view has pictures before this one
    Reader r;
    const Addr row = r.ptr(place->things, 24);
    const auto thing = [&](bool there) { place->put(place->things, 32, row + (there ? 8 : 0)); };
    const auto cut = [&](bool now) { place->put(place->frame, 0x140, uint8_t{now}); };
    enum class Sky { None, Black, Blue, Partly, Unread, Lost };   // Unread: nor are the stars before it. Lost: nobody knows whether there is one
    const auto given = [](Sky of) {
        auto e = std::make_shared<own::Effects>();
        if (of != Sky::None && of != Sky::Unread && of != Sky::Lost) e->sky.ramp.assign(2, {0, 0, of == Sky::Black ? 0.0f : 0.5f});
        e->sky.partly = of == Sky::Partly;
        e->sky.unread = of == Sky::Unread || of == Sky::Lost;
        auto stars = std::make_shared<own::Particles>();
        stars->left_out = of == Sky::Unread;
        e->particles = stars;
        Given g;
        g.effects = std::move(e);
        return g;
    };
    using own::Shown;
    uint32_t casters = 0;                    // of the last scene that was read: rows of the sun's lists that were left out
    for (const bool apart : {false, true}) {
        // What is shown of it, Ours or why not.
        const auto read = [&](Sky sky) {
            const auto graph = own::new_graph_frame();
            own::FrameScene here, *before = own::scene_of_graph(&here);
            std::shared_ptr<own::Reading> reading;
            if (apart) reading = own_read_apart(place->stack.c, given(sky));
            else own_read_frame(place->stack.c, given(sky));
            own::scene_of_graph(before);
            if (here.world) casters = here.world->in_sun_lists;
            if (!apart) return here.world ? Shown::Ours : own::why_none(&here);
            if (!reading) return Shown::Nothing;
            own::scene_promised(*graph, reading);
            own::graph_recorded(*graph);
            nvn::be::gpu::own_settle(*graph, true);
            own::finish_readings(false);
            if (reading->scene.world) casters = reading->scene.world->in_sun_lists;
            CHECK_EQ(graph->scene != nullptr, reading->scene.world != nullptr);
            CHECK(!graph->scene || (graph->scene->world->shows() && graph->width == 1920 && graph->height == 1080));
            return graph->scene ? Shown::Ours : own::why_none(&reading->scene);
        };
        thing(false);
        CHECK(read(Sky::Black) == Shown::Empty);
        CHECK(read(Sky::None) == Shown::Empty);
        CHECK(read(Sky::Partly) == Shown::Unsure);     // it does not begin like this
        CHECK(read(Sky::Blue) == Shown::Ours);
        CHECK(read(Sky::Partly) == Shown::Ours);       // but it goes on
        CHECK(read(Sky::Unread) == Shown::Unsure);     // for a moment nobody knows what is behind it
        CHECK(read(Sky::Partly) == Shown::Ours);
        CHECK(read(Sky::Blue) == Shown::Ours);
        cut(true);
        CHECK(read(Sky::Partly) == Shown::Unsure);
        cut(false);
        CHECK(read(Sky::Partly) == Shown::Unsure);
        thing(true);
        CHECK(read(Sky::Partly) == Shown::Ours);
        thing(false);
        CHECK(read(Sky::Partly) == Shown::Ours);
        CHECK(read(Sky::Black) == Shown::Empty);
        CHECK(read(Sky::Partly) == Shown::Unsure);
        // With nobody in it, too, a sky that was not read is not a view without anything. It ends nothing.
        CHECK(read(Sky::Lost) == Shown::Unsure);
        CHECK(read(Sky::Blue) == Shown::Ours);
        CHECK(read(Sky::Lost) == Shown::Unsure);
        CHECK(read(Sky::Partly) == Shown::Ours);
        CHECK(read(Sky::None) == Shown::Empty);
        CHECK(read(Sky::Partly) == Shown::Unsure);
        // Without its light it does not begin, but it goes on.
        const auto light_there = [&](bool now) { place->put(place->sun, 0, now ? mem::kMainBase + 0x2008808 : Addr{0}); };
        light_there(false);
        CHECK(read(Sky::Blue) == Shown::Unsure);
        light_there(true);
        CHECK(read(Sky::Blue) == Shown::Ours && casters == 0);
        light_there(false);
        CHECK(read(Sky::Blue) == Shown::Ours);
        light_there(true);
        CHECK(read(Sky::Black) == Shown::Empty);
        // What only casts shadows need not be in the view: ours begins although a row of the sun's list cannot be read.
        place->sun_with_an_unreadable_row(true);
        CHECK(read(Sky::Blue) == Shown::Ours && casters == 1);
        place->sun_with_an_unreadable_row(false);
        CHECK(read(Sky::Blue) == Shown::Ours && casters == 0);
        // What the camera sees does: nobody knows what is missing, so the scene is lost and not drawn with a hole.
        thing(true);
        CHECK(read(Sky::Blue) == Shown::Ours);
        place->an_unreadable_row(true);
        CHECK(read(Sky::Blue) == Shown::NotRead);
        place->an_unreadable_row(false);
        CHECK(read(Sky::Blue) == Shown::Ours);
        thing(false);
        CHECK(read(Sky::Black) == Shown::Empty);
    }
    own::stop_readings();
    config_set("gfx", "own_reading_thread", "false");
    config_set("gfx", "own_renderer_parts", "all");
    config_set("gfx", "own_renderer", "false");
    own::configure();
    snapshot_span = usual;
}

// As when the game gives memory back between the check and the read: the scene is lost, and nothing else.
// The log at level debug tells of three scenes before the game's mark for the eye and of three after it, and of no others.
NXTEST(the_log_tells_of_the_mark_for_the_eye) {
    struct Hears {                            // the lines about the eye
        int start = 0, sun = 0, before = 0, after = 0;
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
            if (!has("eye, read in scene")) return;
            start += has(": the game's mark");
            sun += has(": the sun changed");
            before += has(": before");
            after += has(": after");
        }
    };
    alignas(16) static std::array<uint8_t, 65536> light = {};
    g_away = address(light.data());          // nothing is gone here
    const auto usual = std::exchange(snapshot_span, there);
    config_set("gfx", "own_renderer", "true");
    config_set("gfx", "own_renderer_parts", "world,lighting");
    own::configure();
    const auto place = std::make_unique<Place>(address(light.data()));
    REQUIRE(place->table);
    const auto read = [&](uint32_t starts, int times) {
        for (int i = 0; i < times; ++i) {
            auto e = std::make_shared<own::Effects>();
            e->view = 7;
            e->exposure.starts = starts;
            Given given;
            given.effects = std::move(e);
            own::FrameScene got, *before = own::scene_of_graph(&got);
            own_read_frame(place->stack.c, given);
            own::scene_of_graph(before);
            CHECK(got.world && got.light);
        }
    };
    {
        Hears hears;
        read(1, 8);
        hears.start = hears.before = hears.after = 0;         // the first ones may follow another test's
        read(1, 5);
        CHECK(!hears.start && !hears.before && !hears.after);
        read(2, 8);
        CHECK_EQ(hears.start, 1);
        CHECK_EQ(hears.before, 3);
        CHECK_EQ(hears.after, 3);
        // The sun of a day that goes on moves a little in every scene, and is not told. One twice as bright is, once.
        const auto sun = [](float bright) {
            const std::array<float, 8> rows = {0, -1, 0, 0, bright, bright, bright, 0};      // its way, its light
            std::memcpy(light.data(), rows.data(), sizeof rows);
        };
        sun(1000);
        read(2, 8);
        hears.start = hears.sun = hears.before = hears.after = 0;
        for (int i = 1; i <= 6; ++i) {
            sun(1000 - 0.5f * static_cast<float>(i));
            read(2, 1);
        }
        CHECK(!hears.start && !hears.sun && !hears.before && !hears.after);
        sun(2000);
        read(2, 8);
        CHECK(!hears.start);
        CHECK_EQ(hears.sun, 1);
        CHECK_EQ(hears.before, 3);
        CHECK_EQ(hears.after, 3);
    }
    light = {};
    config_set("gfx", "own_renderer_parts", "all");
    config_set("gfx", "own_renderer", "false");
    own::configure();
    snapshot_span = usual;
}

NXTEST(memory_that_goes_while_the_thread_reads) {
    uint8_t* page = nullptr;                 // where the game's memory lies: a fault anywhere else is a mistake of ours, and not caught
    for (Addr at = mem::kAliasBase; !page && at < mem::kAliasBase + 0x10000000; at += 65536)
        page = static_cast<uint8_t*>(VirtualAlloc(reinterpret_cast<void*>(at), 65536, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    REQUIRE(page);
    const auto scene = [] {
        auto s = std::make_shared<own::Scene>();
        s->draws.resize(2);
        return s;
    };
    int whole = -1;
    const auto lost = own::start_reading([&](own::Reading&) {
        auto s = scene();
        whole = guarded([&] {
            VirtualFree(page, 65536, MEM_DECOMMIT);
            s->width = *const_cast<volatile uint32_t*>(reinterpret_cast<uint32_t*>(page));
        });
        if (whole) own::publish(s);
    });
    const auto next = own::start_reading([&](own::Reading&) { own::publish(scene()); });
    own::finish_readings(true);
    CHECK_EQ(whole, 0);
    CHECK(!lost->scene.world);
    CHECK(next->scene.world != nullptr);
    VirtualFree(page, 0, MEM_RELEASE);
}
