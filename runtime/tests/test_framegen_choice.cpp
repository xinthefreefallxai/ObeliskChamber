// SPDX-License-Identifier: GPL-3.0-or-later
// Whose depth and motion frame generation gets (src/gfx/extras/framegen_choice.h), frame by frame.
#include "../src/gfx/extras/framegen_choice.h"
#include "../src/gfx/nvn/nvn_memo_list.h"
#include "../src/gfx/nvn/nvn_proven.h"

#include "test_framework.h"
NXTEST_GROUP(framegen_choice)

namespace {
using nxrt::extras::FgChoice;
using nxrt::extras::FgRetired;
using nxrt::extras::FgSource;
using Take = FgChoice::Take;
}  // namespace

NXTEST(the_game_alone) {
    FgChoice c;
    for (int i = 0; i < 3; ++i) {
        CHECK(c.offer(FgSource::Game) == Take::First);
        CHECK(c.offer(FgSource::Game) == Take::No);   // a second evaluation
        CHECK(c.now() == FgSource::Game && !c.switched());
        c.next_frame();
        CHECK(c.now() == FgSource::None);
    }
    CHECK(c.offer(FgSource::Game) == Take::First);
    c.forget();                                       // the second evaluation got a frame index of its own
    CHECK(c.offer(FgSource::Game) == Take::First);
}

NXTEST(ours_over_the_games) {
    FgChoice c;
    CHECK(c.offer(FgSource::Game) == Take::First);
    CHECK(c.offer(FgSource::Own) == Take::Instead);
    CHECK(c.offer(FgSource::Game) == Take::No);       // nothing takes the shown picture's away again
    CHECK(c.offer(FgSource::Own) == Take::No);
    CHECK(c.now() == FgSource::Own && !c.switched());
    c.next_frame();
    CHECK(c.offer(FgSource::Own) == Take::First);     // the game's scene was left out
    CHECK(!c.switched());
}

NXTEST(ours_comes_and_goes) {
    FgChoice c;
    c.offer(FgSource::Own);
    c.next_frame();
    c.offer(FgSource::Game);
    CHECK(c.switched());
    c.offer(FgSource::Own);                           // it came after all
    CHECK(!c.switched());
    c.next_frame();
    c.next_frame();                                   // a menu without a scene
    CHECK(!c.switched());
    c.offer(FgSource::Game);
    CHECK(c.switched());
    c.next_frame();
    c.offer(FgSource::Game);
    CHECK(!c.switched());
}

NXTEST(generated_between_two) {
    FgChoice c;
    CHECK(!c.generate(true));                         // nothing before it
    CHECK(c.generate(true) && c.generate(true));
    CHECK(!c.generate(false));
    CHECK(!c.generate(true) && c.generate(true));
    c.break_off();                                    // another swapchain
    CHECK(!c.generate(true) && c.generate(true));
}

// A frame that is made and never shown (a window without a size, no image in time): the next one gets its own depth and motion.
NXTEST(never_shown) {
    for (const FgSource source : {FgSource::Game, FgSource::Own}) {
        FgChoice c;
        for (int i = 0; i < 2; ++i) {
            CHECK(c.offer(source) == Take::First);
            CHECK_EQ(c.generate(true), i == 1);
            c.next_frame();
        }
        for (int i = 0; i < 3; ++i) {
            CHECK(c.offer(source) == Take::First);
            c.skipped();
            CHECK(c.now() == FgSource::None);
        }
        CHECK(c.offer(source) == Take::First);
        CHECK(!c.generate(true));                     // its motion starts at one that nobody saw
        c.next_frame();
        CHECK(c.offer(source) == Take::First && c.generate(true));
        c.leave_out();
        c.skipped();
        CHECK(c.offer(source) == Take::First);        // that was the last frame's
    }
}

// The copy or the tags of an offer did not work.
NXTEST(an_offer_that_fails) {
    FgChoice c;
    CHECK(c.offer(FgSource::Game) == Take::First);
    c.failed();
    CHECK(c.now() == FgSource::None);
    CHECK(c.offer(FgSource::Game) == Take::First);    // a second evaluation in the same frame, as without our renderer
    c.next_frame();
    c.offer(FgSource::Game);
    c.failed();
    CHECK(c.offer(FgSource::Own) == Take::First);     // ours needs nothing of the game's
    c.next_frame();
    for (const bool instead : {false, true}) {
        if (instead) c.offer(FgSource::Game);
        c.offer(FgSource::Own);
        c.failed();                                   // our picture is shown: the game's do not fit it
        CHECK(c.offer(FgSource::Game) == Take::No && c.offer(FgSource::Own) == Take::No);
        c.next_frame();
    }
    // What failed does not count as the last frame with inputs.
    c.offer(FgSource::Own);
    c.next_frame();
    c.offer(FgSource::Game);
    c.failed();
    c.next_frame();
    c.offer(FgSource::Own);
    CHECK(!c.switched());
}

NXTEST(retired_images) {
    // Shown frames, with the graphics card done, and far behind: the tenth present after it was retired, or when the graphics card is there.
    FgRetired shown, slow;
    for (uint32_t i = 0; i < 9; ++i) CHECK(!shown.present(true, 100 + i, 200) && !slow.present(true, 100 + i, 99));
    CHECK(shown.present(true, 109, 200));
    CHECK(!slow.present(true, 109, 99));
    CHECK(slow.present(true, 110, 100));              // all that could read it was handed over by the first of them
    // A window that stays hidden.
    FgRetired hidden, busy;
    for (uint32_t i = 0; i < 8; ++i) CHECK(!hidden.present(false, 100 + i, 200) && !busy.present(false, 100 + i, 99));
    CHECK(hidden.present(false, 108, 200));
    CHECK(!busy.present(false, 108, 99) && busy.present(false, 109, 101));
    // The count of shown frames starts at the last hidden one.
    FgRetired both;
    for (uint32_t i = 0; i < 5; ++i) CHECK(!both.present(true, 1, 1));
    CHECK(!both.present(false, 1, 1));
    for (uint32_t i = 0; i < 9; ++i) CHECK(!both.present(true, 1, 1));
    CHECK(both.present(true, 1, 1));
}

// A submission fails and the render thread signals the timeline for it.
NXTEST(proven_completion) {
    nxrt::nvn::be::ProvenDone p;
    CHECK_EQ(p.done(0), 0ull);
    CHECK_EQ(p.done(7), 7ull);
    p.failed(10);                                     // 8 and 9 may still run
    CHECK_EQ(p.done(10), 7ull);
    p.failed(11);
    CHECK_EQ(p.done(11), 7ull);
    CHECK_EQ(p.done(12), 12ull);                      // a later one finished, and all before it with it
    CHECK_EQ(p.done(12), 12ull);
    FgRetired image;                                  // retired while 9 was the last
    nxrt::nvn::be::ProvenDone q;
    q.done(7);
    q.failed(10);
    for (uint32_t i = 0; i < 20; ++i) CHECK(!image.present(true, 9 + i, q.done(10)));
    CHECK(image.present(true, 30, q.done(12)));
}

// Whose compute steps are skipped, and with which renderer.
NXTEST(memo_list) {
    using nxrt::nvn::be::MemoList;
    const auto read = [](std::string_view v) { return MemoList::read(v, "13a045cc, 7419dc86"); };
    for (const char* v : {"auto", "Auto", " auto ", "", "1", "on", "TRUE", "yes"}) {
        const MemoList l = read(v);
        CHECK(l.with_ours && l.ignored.empty());
        CHECK_EQ(l.prefixes.size(), 2ull);
        CHECK(l.holds("7419dc8600112233", true) && !l.holds("7419dc8600112233", false));   // not with the game's renderer
        CHECK(!l.holds("1111111100112233", true));
    }
    for (const char* v : {"0", "off", "False", "no"}) {
        const MemoList l = read(v);
        CHECK(l.prefixes.empty() && l.ignored.empty());
        CHECK(!l.holds("13a045cc00112233", true) && !l.holds("13a045cc00112233", false));
    }
    const MemoList l = read("7419DC86;abcdef12, 1 13a045cg");
    CHECK(!l.with_ours);
    CHECK_EQ(l.prefixes.size(), 2ull);
    CHECK_EQ(l.ignored.size(), 2ull);                 // too short, and no such digit
    CHECK(l.holds("7419dc8600112233", false) && l.holds("abcdef1200112233", true) && !l.holds("13a045cc00112233", true));
}

NXTEST(left_out) {
    FgChoice c;
    c.offer(FgSource::Game);
    c.leave_out();
    CHECK(c.now() == FgSource::None);
    CHECK(c.offer(FgSource::Own) == Take::No);
    c.forget();
    CHECK(c.offer(FgSource::Game) == Take::No);
    c.next_frame();
    CHECK(c.offer(FgSource::Game) == Take::First);
}
