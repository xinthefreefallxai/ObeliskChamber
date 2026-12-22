// SPDX-License-Identifier: GPL-3.0-or-later
// Player output processing (src/services/audio_post.cpp): off leaves the frames alone; balance, levels, crossfeed, night mode and the
// speaker test do what the [audio] keys say.
#include <cmath>
#include <cstdint>
#include <vector>

#include "nxrt/audio_post.h"
#include "nxrt/config.h"
#include "test_framework.h"

NXTEST_GROUP(audio_post)

namespace {

using namespace nxrt::audio;

// Sets the [audio] post keys (empty: removed) and reloads them; the test speaker goes off.
void set_keys(const char* night = "off", const char* crossfeed = "off", const char* balance = "0", const char* center = "0",
              const char* surround = "0") {
    nxrt::config_set("audio", "night_mode", night);
    nxrt::config_set("audio", "crossfeed", crossfeed);
    nxrt::config_set("audio", "balance", balance);
    nxrt::config_set("audio", "level_center", center);
    nxrt::config_set("audio", "level_surround", surround);
    nxrt::config_set("audio", "level_lfe", "0");
    nxrt::config_set("audio", "level_height", "0");
    set_post_test(-1);
    post_reload();
}

std::vector<int16_t> sine(uint32_t frames, uint32_t channels, float amp, float hz) {
    std::vector<int16_t> v(static_cast<size_t>(frames) * channels);
    for (uint32_t f = 0; f < frames; f++)
        for (uint32_t c = 0; c < channels; c++)
            v[static_cast<size_t>(f) * channels + c] = static_cast<int16_t>(std::lrint(amp * std::sin(6.2831853f * hz * static_cast<float>(f) / 48000.0f)));
    return v;
}

double rms(const std::vector<int16_t>& v, uint32_t channels, uint32_t c, uint32_t from = 0) {
    double s = 0;
    size_t n = 0;
    for (size_t f = from; f < v.size() / channels; f++, n++) s += static_cast<double>(v[f * channels + c]) * v[f * channels + c];
    return n ? std::sqrt(s / static_cast<double>(n)) : 0.0;
}

}  // namespace

NXTEST(post_off_leaves_frames_untouched) {
    set_keys();
    CHECK(!post_active());
    std::vector<int16_t> a = sine(480, 6, 12000.0f, 440.0f);
    const std::vector<int16_t> before = a;
    PostState st;
    apply_post_s16(a.data(), 480, 6, 48000, st);
    CHECK(a == before);
}

NXTEST(post_balance_and_levels) {
    set_keys("off", "off", "50", "-6", "-12");
    CHECK(post_active());
    std::vector<int16_t> a = sine(4800, 6, 10000.0f, 440.0f);
    PostState st;
    apply_post_s16(a.data(), 4800, 6, 48000, st);
    const double ref = 10000.0 / std::sqrt(2.0);
    CHECK(std::fabs(rms(a, 6, 0) - ref * 0.5) < 20.0);                     // front left at half (balance right 50%)
    CHECK(std::fabs(rms(a, 6, 1) - ref) < 20.0);                           // front right untouched
    CHECK(std::fabs(rms(a, 6, 2) - ref * std::pow(10.0, -6.0 / 20)) < 20.0);    // centre -6 dB
    CHECK(std::fabs(rms(a, 6, 3) - ref) < 20.0);                           // LFE untouched
    CHECK(std::fabs(rms(a, 6, 4) - ref * 0.5 * std::pow(10.0, -12.0 / 20)) < 20.0);   // back left: balance and surround level
    CHECK(std::fabs(rms(a, 6, 5) - ref * std::pow(10.0, -12.0 / 20)) < 20.0);         // back right: surround level
    set_keys();
}

NXTEST(post_crossfeed_keeps_centre_level_and_leaks_one_side) {
    set_keys("off", "strong");
    // A low tone on both sides keeps its level.
    std::vector<int16_t> both = sine(9600, 2, 10000.0f, 100.0f);
    PostState st;
    apply_post_s16(both.data(), 9600, 2, 48000, st);
    CHECK(std::fabs(rms(both, 2, 0, 4800) - 10000.0 / std::sqrt(2.0)) < 150.0);
    // ... and so does a 3 kHz tone on both sides (only the lows are blended, so dialogue keeps its tone).
    std::vector<int16_t> both_hi = sine(9600, 2, 10000.0f, 3000.0f);
    PostState sth;
    apply_post_s16(both_hi.data(), 9600, 2, 48000, sth);
    CHECK(std::fabs(rms(both_hi, 2, 0, 4800) - 10000.0 / std::sqrt(2.0)) < 0.06 * 10000.0 / std::sqrt(2.0));
    // A spatial sink (Windows renders for headphones) gets no crossfeed.
    std::vector<int16_t> virt = sine(480, 2, 10000.0f, 100.0f);
    for (size_t f = 0; f < 480; f++) virt[f * 2 + 1] = 0;
    std::vector<float> vf(virt.begin(), virt.end());
    PostState stv;
    stv.virtualized = true;
    apply_post(vf.data(), 480, 2, roles_for(2), 48000, stv);
    for (size_t f = 0; f < 480; f++) CHECK_EQ(vf[f * 2 + 1], 0.0f);
    // A low tone on the left only reaches the right, quieter.
    std::vector<int16_t> left = sine(9600, 2, 10000.0f, 100.0f);
    for (size_t f = 0; f < 9600; f++) left[f * 2 + 1] = 0;
    PostState st2;
    apply_post_s16(left.data(), 9600, 2, 48000, st2);
    const double l = rms(left, 2, 0, 4800), r = rms(left, 2, 1, 4800);
    CHECK(r > 0.2 * l && r < 0.6 * l);
    // 5.1 output is not crossfed.
    std::vector<int16_t> six = sine(480, 6, 10000.0f, 100.0f);
    const std::vector<int16_t> six_before = six;
    PostState st3;
    apply_post_s16(six.data(), 480, 6, 48000, st3);
    CHECK(six == six_before);
    set_keys();
}

NXTEST(post_night_mode_lifts_quiet_and_holds_loud) {
    set_keys("night");
    std::vector<int16_t> quiet = sine(48000, 2, 600.0f, 440.0f);   // about -35 dBFS: below the threshold, left as it is (no make-up gain)
    PostState st;
    apply_post_s16(quiet.data(), 48000, 2, 48000, st);
    CHECK(rms(quiet, 2, 0, 24000) > 0.97 * 600.0 / std::sqrt(2.0));
    CHECK(rms(quiet, 2, 0, 24000) < 1.03 * 600.0 / std::sqrt(2.0));
    std::vector<int16_t> loud = sine(48000, 2, 30000.0f, 440.0f);   // near full scale: turned down, and never past the ceiling
    PostState st2;
    apply_post_s16(loud.data(), 48000, 2, 48000, st2);
    CHECK(rms(loud, 2, 0, 24000) < 0.5 * 30000.0 / std::sqrt(2.0));   // about -12 dB
    int peak = 0;
    for (int16_t v : loud) peak = std::max(peak, std::abs(static_cast<int>(v)));
    CHECK(peak <= 32001);
    // A quiet main mix with a loud LFE: the make-up gain must not push the LFE past the ceiling either.
    std::vector<int16_t> lfe = sine(48000, 6, 300.0f, 60.0f);
    for (size_t f = 0; f < 48000; f++) lfe[f * 6 + 3] = static_cast<int16_t>(std::lrint(25000.0f * std::sin(6.2831853f * 40.0f * f / 48000.0f)));
    PostState st3;
    apply_post_s16(lfe.data(), 48000, 6, 48000, st3);
    int lfe_peak = 0;
    for (size_t f = 0; f < 48000; f++) lfe_peak = std::max(lfe_peak, std::abs(static_cast<int>(lfe[f * 6 + 3])));
    CHECK(lfe_peak <= 32001);
    set_keys();
}

NXTEST(post_speaker_test_plays_one_speaker_only) {
    set_keys();
    set_post_test(static_cast<int>(Speaker::FC));
    CHECK(post_active());
    std::vector<int16_t> a = sine(4800, 6, 10000.0f, 440.0f);
    PostState st;
    apply_post_s16(a.data(), 4800, 6, 48000, st);
    for (uint32_t c = 0; c < 6; c++) {
        if (c == 2) CHECK(std::fabs(rms(a, 6, c) - 3277.0) < 900.0);   // about -20 dBFS of pink noise
        else CHECK_EQ(rms(a, 6, c), 0.0);
    }
    set_post_test(-1);
    CHECK(!post_active());
}
