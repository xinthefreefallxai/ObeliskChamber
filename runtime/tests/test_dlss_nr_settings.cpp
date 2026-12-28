// SPDX-License-Identifier: GPL-3.0-or-later
// DLSS 5's settings and answers (src/gfx/nvn/dlss_nr_settings.h). Pure data, no GPU and none of NVIDIA's files.
#include "../src/gfx/nvn/dlss_nr_settings.h"

#include <limits>

#include "test_framework.h"
NXTEST_GROUP(dlss_nr_settings)

namespace nr = nxrt::nvn::be::dlss_nr;

NXTEST(the_working_size_is_a_multiple_of_8_within_the_picture) {
    CHECK_EQ(nr::extent(3840, 65), 2496u);
    CHECK_EQ(nr::extent(2160, 65), 1408u);
    CHECK_EQ(nr::extent(2162, 100), 2162u);   // all of it: the picture's own size
    CHECK_EQ(nr::extent(3840, 5), 960u);      // 25 % at least
    CHECK_EQ(nr::extent(10, 50), 8u);
    CHECK_EQ(nr::extent(5, 50), 5u);          // never larger than the picture
}

NXTEST(settings_are_held_in_range) {
    nr::Model m;
    m.intensity = 9;
    m.structure = std::numeric_limits<float>::quiet_NaN();
    m.skin = -0.5f;
    m.style = 7;
    m.scale = 0;
    m = m.clamped();
    CHECK_EQ(m.intensity, 2.0f);
    CHECK_EQ(m.structure, 1.22f);
    CHECK_EQ(m.skin, -1.0f);
    CHECK_EQ(m.style, 2);
    CHECK_EQ(m.scale, 25);
    CHECK(nr::Model().clamped() == nr::Model());   // the defaults are in range
    nr::Blend b;
    b.guard = 0;   // the shader divides by it
    CHECK_EQ(b.clamped().guard, 1.0f);
}

NXTEST(an_edit_reaches_the_model_once_it_holds_still) {
    nr::Edits e;
    nr::Model m;
    e.made(m, 10000);
    CHECK(!e.due(m, 20000));
    m.intensity = 1.0f;
    CHECK(!e.due(m, 20000));
    CHECK(!e.due(m, 20300));
    m.intensity = 0.9f;   // still being moved
    CHECK(!e.due(m, 20400));
    CHECK(!e.due(m, 20700));
    CHECK(e.due(m, 20750));
    e.made(m, 20750);
    CHECK(!e.due(m, 30000));
    e.made(m, 30000);
    m.scale = 50;
    CHECK(!e.due(m, 30100));
    CHECK(!e.due(m, 31900));   // two seconds between two makes
    CHECK(e.due(m, 32000));
}

NXTEST(nvidias_answers) {
    CHECK(nr::capability(true, true, nr::kNgxSuccess, false) == nr::Issue::None);
    CHECK(nr::capability(true, true, nr::kNgxSuccess, true) == nr::Issue::NeedsDriver);
    CHECK(nr::capability(true, false, nr::kNgxNotSupported, false) == nr::Issue::GpuRefused);
    CHECK(nr::capability(true, false, 0, false) == nr::Issue::Unavailable);
    CHECK(nr::capability(false, false, 0, false) == nr::Issue::Unavailable);
    CHECK(nr::failure(nr::kNgxOutOfMemory) == nr::Issue::OutOfMemory);
    CHECK(nr::failure(nr::kNgxFail | 11) == nr::Issue::Failed);
    CHECK(nr::ngx_failed(nr::kNgxFail));
    CHECK(!nr::ngx_failed(nr::kNgxSuccess));
    for (int i = 1; i <= static_cast<int>(nr::Issue::Failed); ++i) CHECK(nr::message(static_cast<nr::Issue>(i))[0] != 0);
}

NXTEST(only_rtx_50_cards_are_offered_it) {
    CHECK(nr::gpu_may_run(0x10DE, 0x2B85));    // RTX 5090
    CHECK(nr::gpu_may_run(0x10DE, 0x2D04));    // RTX 5060 Ti
    CHECK(!nr::gpu_may_run(0x10DE, 0x2684));   // RTX 4090
    CHECK(!nr::gpu_may_run(0x10DE, 0x2203));   // RTX 3090 Ti
    CHECK(!nr::gpu_may_run(0x1002, 0x7550));   // an AMD card with a larger id
}
