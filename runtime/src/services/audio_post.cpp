// SPDX-License-Identifier: GPL-3.0-or-later
// Player output processing on the final mix: night mode, headphone crossfeed, balance, speaker levels and the speaker test (see
// include/nxrt/audio_post.h). Our own code. The crossfeed is the usual delayed, low-passed blend of the opposite side (the idea of
// Benjamin Bauer's 1961 stereophonic-to-binaural filter, in its simplest one-pole form); the pink noise of the speaker test uses Paul
// Kellet's well-known filter coefficients.
#include "nxrt/audio_post.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>

#include "nxrt/config.h"

namespace nxrt::audio {
namespace {

std::mutex g_mu;          // g_settings and g_status
PostSettings g_settings;
std::string g_status;
std::atomic<bool> g_active{false};
std::atomic<uint32_t> g_gen{0};   // bumped on every change: a sink's filter state starts fresh when an option changes
std::vector<Speaker> g_roles;    // the speakers the open output has (for the speaker test's list)
std::chrono::steady_clock::time_point g_test_until{};   // the speaker test stops by itself then

constexpr Speaker kRoles2[2] = {Speaker::FL, Speaker::FR};
constexpr Speaker kRoles6[6] = {Speaker::FL, Speaker::FR, Speaker::FC, Speaker::LFE, Speaker::BL, Speaker::BR};

bool is_left(Speaker s) { return s == Speaker::FL || s == Speaker::BL || s == Speaker::SL || s == Speaker::TFL || s == Speaker::TBL; }
bool is_right(Speaker s) { return s == Speaker::FR || s == Speaker::BR || s == Speaker::SR || s == Speaker::TFR || s == Speaker::TBR; }

// Which [audio] level_* key a speaker follows: 0 centre, 1 surround, 2 LFE, 3 height, -1 none (the fronts are the reference).
int level_group(Speaker s) {
    switch (s) {
        case Speaker::FC: return 0;
        case Speaker::BL: case Speaker::BR: case Speaker::SL: case Speaker::SR: return 1;
        case Speaker::LFE: return 2;
        case Speaker::TFL: case Speaker::TFR: case Speaker::TBL: case Speaker::TBR: return 3;
        default: return -1;
    }
}

int parse_choice(const std::string& v, const char* const* names, int n) {
    std::string l;
    for (char c : v) l += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    for (int i = 0; i < n; i++)
        if (l == names[i]) return i;
    if (l == "on" || l == "true" || l == "yes") return 1;
    const int k = std::atoi(l.c_str());
    return k >= 0 && k < n ? k : 0;
}

float clamp_level(double db) { return static_cast<float>(std::clamp(db, -12.0, 0.0)); }

bool any_on(const PostSettings& s) {
    if (s.night || s.crossfeed || s.balance != 0.0f || s.test >= 0) return true;
    for (float d : s.level_db)
        if (d != 0.0f) return true;
    return false;
}

void publish(const PostSettings& s) {
    g_settings = s;
    g_active.store(any_on(s), std::memory_order_relaxed);
    g_gen.fetch_add(1, std::memory_order_relaxed);
}

// Caller holds g_mu. The speaker test stops by itself 30 s after it started, also when nothing plays (the menu then shows it off).
void expire_test_locked() {
    if (g_settings.test >= 0 && std::chrono::steady_clock::now() >= g_test_until) {
        PostSettings s = g_settings;
        s.test = -1;
        publish(s);
    }
}

struct Loaded {
    Loaded() { post_reload(); }
};

void ensure_loaded() { static Loaded once; }

float db_to_gain(float db) { return std::pow(10.0f, db / 20.0f); }

// Night mode presets: threshold (dBFS), ratio, make-up gain (dB). No make-up gain: the mode only turns loud moments down (battles,
// music swells: about -6 dB on Reduced, -15 dB on Night at -10 dBFS), and nothing ever comes out louder than with it off. The player
// can raise the volume to taste. (Earlier versions used +4 / +10 dB, then +2 / +5 dB; Kai heard the first as making everything loud.)
struct NightPreset {
    float threshold, ratio, makeup;
};
constexpr NightPreset kNight[3] = {{0, 1, 0}, {-22.0f, 2.0f, 0.0f}, {-30.0f, 4.0f, 0.0f}};
constexpr float kFullScale = 32768.0f;
constexpr float kCeiling = 32000.0f;   // about -0.2 dBFS, as the volume boost's limiter

void night(float* x, uint32_t frames, uint32_t ch, const Speaker* roles, uint32_t rate, const NightPreset& p, PostState& st) {
    const float r = static_cast<float>(rate ? rate : 48000);
    const float attack = 1.0f - std::exp(-1.0f / (0.005f * r));
    const float release = 1.0f - std::exp(-1.0f / (0.25f * r));
    const float limit_release = 1.0f - std::exp(-1.0f / (0.1f * r));
    const float slope = 1.0f - 1.0f / p.ratio;
    for (uint32_t f = 0; f < frames; f++) {
        float* s = x + static_cast<size_t>(f) * ch;
        float peak = 0.0f, peak_all = 0.0f;   // the detector leaves the LFE out; the limiter keeps every channel under the ceiling
        for (uint32_t c = 0; c < ch; c++) {
            const float a = std::fabs(s[c]);
            peak_all = std::max(peak_all, a);
            if (roles[c] != Speaker::LFE) peak = std::max(peak, a);
        }
        const float level = peak > 1.0f ? 20.0f * std::log10(peak / kFullScale) : -120.0f;
        st.env_db += (level - st.env_db) * (level > st.env_db ? attack : release);
        const float over = st.env_db - p.threshold;
        float g = db_to_gain((over > 0.0f ? -over * slope : 0.0f) + p.makeup);
        // the make-up gain can push peaks past full scale: an instant-attack limiter on the result
        const float out_peak = peak_all * g;
        float want = out_peak > kCeiling ? kCeiling / out_peak : 1.0f;
        if (want < st.limit) st.limit = want;
        else st.limit += (want - st.limit) * limit_release;
        g *= st.limit;
        for (uint32_t c = 0; c < ch; c++) s[c] *= g;
    }
}

// Only the low band (one-pole split at ~700 Hz) is blended: each side's lows become (own + g * other's delayed lows) / (1 + g), its
// highs pass as they are. A sound on both sides keeps its level and tone (up to the 0.3 ms delay); a sound on one side gets the other
// side's share below ~700 Hz.
void crossfeed(float* x, uint32_t frames, uint32_t rate, int amount, PostState& st) {
    const float g = amount == 2 ? 0.5f : 0.3f;   // the opposite side's lows at -6 dB (strong) or about -10.5 dB (light)
    const float norm = 1.0f / (1.0f + g);
    const float a = 1.0f - std::exp(-2.0f * 3.14159265f * 700.0f / static_cast<float>(rate ? rate : 48000));
    const uint32_t delay = std::min<uint32_t>(31, static_cast<uint32_t>(std::lround(0.0003 * (rate ? rate : 48000))));   // ~0.3 ms
    for (uint32_t f = 0; f < frames; f++) {
        float* s = x + static_cast<size_t>(f) * 2;
        const uint32_t w = st.xf_pos & 31u, r = (st.xf_pos - delay) & 31u;
        st.xf_delay[0][w] = s[0], st.xf_delay[1][w] = s[1];
        st.xf_lp[0] += a * (st.xf_delay[0][r] - st.xf_lp[0]);   // delayed lows, for the other side
        st.xf_lp[1] += a * (st.xf_delay[1][r] - st.xf_lp[1]);
        st.xf_own[0] += a * (s[0] - st.xf_own[0]);               // own lows, undelayed
        st.xf_own[1] += a * (s[1] - st.xf_own[1]);
        s[0] += (st.xf_own[0] + g * st.xf_lp[1]) * norm - st.xf_own[0];
        s[1] += (st.xf_own[1] + g * st.xf_lp[0]) * norm - st.xf_own[1];
        st.xf_pos++;
    }
}

float pink(PostState& st) {
    st.noise = st.noise * 1664525u + 1013904223u;
    const float w = static_cast<float>(static_cast<int32_t>(st.noise)) / 2147483648.0f;
    float* b = st.pink;
    b[0] = 0.99886f * b[0] + w * 0.0555179f;
    b[1] = 0.99332f * b[1] + w * 0.0750759f;
    b[2] = 0.96900f * b[2] + w * 0.1538520f;
    b[3] = 0.86650f * b[3] + w * 0.3104856f;
    b[4] = 0.55000f * b[4] + w * 0.5329522f;
    b[5] = -0.7616f * b[5] - w * 0.0168980f;
    const float out = b[0] + b[1] + b[2] + b[3] + b[4] + b[5] + b[6] + w * 0.5362f;
    b[6] = w * 0.115926f;
    return out;
}

}  // namespace

const Speaker* roles_for(uint32_t channels) { return channels == 6 ? kRoles6 : channels == 2 ? kRoles2 : nullptr; }

const char* speaker_name(Speaker s) {
    static const char* const kNames[] = {"Front Left", "Front Right", "Centre", "Subwoofer", "Back Left", "Back Right", "Side Left",
                                         "Side Right", "Top Front Left", "Top Front Right", "Top Back Left", "Top Back Right"};
    const auto i = static_cast<size_t>(s);
    return i < std::size(kNames) ? kNames[i] : "?";
}

void post_reload() {
    static const char* const kNightNames[] = {"off", "reduced", "night"};
    static const char* const kCrossNames[] = {"off", "light", "strong"};
    PostSettings s;
    s.night = parse_choice(config_get_str("audio", "night_mode", "off"), kNightNames, 3);
    s.crossfeed = parse_choice(config_get_str("audio", "crossfeed", "off"), kCrossNames, 3);
    s.balance = static_cast<float>(std::clamp(config_get_int("audio", "balance", 0), static_cast<int64_t>(-100), static_cast<int64_t>(100))) / 100.0f;
    s.level_db[0] = clamp_level(config_get_double("audio", "level_center", 0.0));
    s.level_db[1] = clamp_level(config_get_double("audio", "level_surround", 0.0));
    s.level_db[2] = clamp_level(config_get_double("audio", "level_lfe", 0.0));
    s.level_db[3] = clamp_level(config_get_double("audio", "level_height", 0.0));
    std::lock_guard<std::mutex> lk(g_mu);
    s.test = g_settings.test;
    publish(s);
}

void set_post_test(int speaker) {
    ensure_loaded();
    std::lock_guard<std::mutex> lk(g_mu);
    PostSettings s = g_settings;
    s.test = speaker >= 0 && speaker < static_cast<int>(Speaker::Count) ? speaker : -1;
    g_test_until = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    publish(s);
}

PostSettings post_settings() {
    ensure_loaded();
    std::lock_guard<std::mutex> lk(g_mu);
    expire_test_locked();
    return g_settings;
}

bool post_active() {
    ensure_loaded();
    if (!g_active.load(std::memory_order_relaxed)) return false;
    std::lock_guard<std::mutex> lk(g_mu);
    expire_test_locked();
    return g_active.load(std::memory_order_relaxed);
}

void set_output_roles(const Speaker* roles, uint32_t channels) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_roles.assign(roles, roles + (roles ? channels : 0));
}

std::vector<Speaker> output_roles() {
    std::lock_guard<std::mutex> lk(g_mu);
    return g_roles;
}

void apply_post(float* x, uint32_t frames, uint32_t channels, const Speaker* roles, uint32_t rate, PostState& st) {
    if (!x || !roles || channels == 0 || frames == 0 || !post_active()) return;
    const PostSettings s = post_settings();
    const uint32_t gen = g_gen.load(std::memory_order_relaxed);
    if (gen != st.gen) {   // an option changed: start the filters and detectors fresh (no stale delay line or envelope)
        const bool virtualized = st.virtualized;
        st = PostState{};
        st.gen = gen;
        st.virtualized = virtualized;
    }
    if (s.test >= 0) {   // the speaker test: pink noise at about -20 dBFS on that speaker alone, the game silent meanwhile
        std::memset(x, 0, static_cast<size_t>(frames) * channels * sizeof(float));
        for (uint32_t c = 0; c < channels; c++) {
            if (static_cast<int>(roles[c]) != s.test) continue;
            for (uint32_t f = 0; f < frames; f++) x[static_cast<size_t>(f) * channels + c] = pink(st) * (0.1f * kFullScale / 1.77f);   // the filter's RMS is about 1.77
        }
        return;
    }
    if (s.night > 0) night(x, frames, channels, roles, rate, kNight[s.night], st);
    if (s.crossfeed > 0 && channels == 2 && !st.virtualized) crossfeed(x, frames, rate, s.crossfeed, st);
    float gain[static_cast<size_t>(Speaker::Count)];
    bool any = false;
    for (uint32_t c = 0; c < channels && c < static_cast<uint32_t>(Speaker::Count); c++) {
        float g = 1.0f;
        const int grp = level_group(roles[c]);
        if (grp >= 0 && s.level_db[grp] != 0.0f) g *= db_to_gain(s.level_db[grp]);
        if (s.balance > 0.0f && is_left(roles[c])) g *= 1.0f - s.balance;
        if (s.balance < 0.0f && is_right(roles[c])) g *= 1.0f + s.balance;
        gain[c] = g;
        any = any || g != 1.0f;
    }
    if (!any) return;
    for (uint32_t f = 0; f < frames; f++) {
        float* p = x + static_cast<size_t>(f) * channels;
        for (uint32_t c = 0; c < channels && c < static_cast<uint32_t>(Speaker::Count); c++) p[c] *= gain[c];
    }
}

void apply_post_s16(int16_t* pcm, uint32_t frames, uint32_t channels, uint32_t rate, PostState& st) {
    const Speaker* roles = roles_for(channels);
    if (!pcm || !roles || frames == 0 || !post_active()) return;
    thread_local std::vector<float> buf;
    buf.resize(static_cast<size_t>(frames) * channels);
    for (size_t i = 0; i < buf.size(); i++) buf[i] = pcm[i];
    apply_post(buf.data(), frames, channels, roles, rate, st);
    for (size_t i = 0; i < buf.size(); i++) pcm[i] = static_cast<int16_t>(std::lrint(std::clamp(buf[i], -32768.0f, 32767.0f)));
}

void set_output_status(const std::string& s) {
    std::lock_guard<std::mutex> lk(g_mu);
    g_status = s;
}

std::string output_status() {
    std::lock_guard<std::mutex> lk(g_mu);
    return g_status;
}

}  // namespace nxrt::audio
