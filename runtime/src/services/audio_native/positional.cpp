// SPDX-License-Identifier: GPL-3.0-or-later
// [audio] positional: the per-voice table of 3D sound positions the game side reports, the renderer's debug check of it, and our own
// panning of those voices (positional.h).
#include "positional.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

#include "../audren/Integration/IHardwareDevice.h"
#include "audio_log.h"
#include "dsp_switch.h"
#include "mix.h"
#include "nxrt/audio_sink.h"
#include "nxrt/config.h"

namespace nxrt::audio_native::positional {
namespace {

int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// One voice's latest report behind a sequence count: odd while a writer fills it. A writer takes the slot by moving the count from even to
// odd (so two reporting threads never interleave), a reader keeps what it read only when the count was even and unchanged around it.
struct Slot {
    std::atomic<uint32_t> seq{0};
    std::atomic<uint32_t> node_id{0};
    std::atomic<float> x{0}, y{0}, z{0};
    std::atomic<int64_t> ms{0};
    std::atomic<uint32_t> kind{0};
};
std::array<Slot, kMaxVoices> g_slots;

Mode read_mode() {
    std::string v = nxrt::config_get_str("audio", "positional", "false");
    for (char& ch : v) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    Mode m = Mode::Off;
    if (v == "log") m = Mode::Log;
    else if (v == "true" || v == "1" || v == "on" || v == "yes") m = Mode::Pan;
    else if (v != "false" && v != "0" && v != "off" && v != "no" && !v.empty())
        AN_LOG_W("audio", "[audio] positional = %s: unknown (false, log or true), off", v.c_str());
    if (m == Mode::Log) AN_LOG_I("audio", "[audio] positional = log: 3D sound voices reported (debug line every 2 s), the game's mix unchanged");
    if (m == Mode::Pan) AN_LOG_I("audio", "[audio] positional = true: 3D sound voices panned by our renderer (positional_height %.2f)", height());
    return m;
}

constexpr float kPi = 3.14159265358979f;
constexpr float kDeg = kPi / 180.0f;
constexpr float kNear = 1.0f;          // closer than this (listener-space units): spread toward every ear-level speaker
constexpr int64_t kMaxAgeMs = 1000;    // a report older than this isn't used (the sound stopped updating; a load hitch can stall it for a while)
constexpr float kCeiling = 29205.0f;   // the bus limiter's ceiling for the sum: -1 dBFS in 16-bit scale
constexpr float kRelease = 0.02f;      // the limiter gain's step back toward 1 per frame (5 ms): about 250 ms

struct Speaker {
    float az;    // degrees, 0 ahead, positive to the right
    uint32_t ch;
};
// Each ring sorted by azimuth, from -180.
constexpr Speaker kRing12[] = {{-135, 4}, {-90, 6}, {-30, 0}, {0, 2}, {30, 1}, {90, 7}, {135, 5}};   // BL SL FL FC FR SR BR
constexpr Speaker kTop12[] = {{-135, 10}, {-45, 8}, {45, 9}, {135, 11}};                          // TBL TFL TFR TBR
constexpr Speaker kRing6[] = {{-110, 4}, {-30, 0}, {0, 2}, {30, 1}, {110, 5}};                     // RL FL FC FR RR

// Pairwise constant-power gains on a ring of speakers for azimuth `az` (degrees), added into g (sum of squares 1).
template <size_t N>
void ring(const Speaker (&s)[N], float az, float scale, float* g) {
    float x = az;
    while (x < s[0].az) x += 360.0f;
    while (x >= s[0].az + 360.0f) x -= 360.0f;
    for (size_t i = 0; i < N; i++) {
        const float a = s[i].az, b = i + 1 < N ? s[i + 1].az : s[0].az + 360.0f;
        if (x < a || x > b) continue;
        const float t = (x - a) / (b - a) * (kPi / 2);
        g[s[i].ch] += scale * std::cos(t);
        g[s[(i + 1) % N].ch] += scale * std::sin(t);
        return;
    }
}

const char* const kEffectNames[] = {"invalid", "buffer mix", "aux", "delay", "reverb", "3D reverb", "biquad filter", "limiter", "capture",
                                    "compressor"};
const char* effect_name(int32_t t) {
    return t >= 0 && static_cast<size_t>(t) < sizeof(kEffectNames) / sizeof(kEffectNames[0]) ? kEffectNames[t] : "unknown";
}

bool any_dry(const uint8_t* in, uint32_t n) {
    for (uint32_t i = 0; i < n; i++)
        if (in[i] < kDry) return true;
    return false;
}

// The type of the first enabled effect of `m` that reads one of its first six buffers (a limiter or compressor on the final mix doesn't
// count: the bus has its own limiter), or -1.
int32_t dry_effect(MixInfo& m, EffectContext& effects, bool final_mix) {
    const ar::Span<int32_t> order = m.EffectProcessingOrderArray();
    const size_t n = std::min<size_t>(order.Length, effects.GetCount());
    for (size_t i = 0; i < n; i++) {
        const int32_t id = order[i];
        if (id == ar::Constants::InvalidProcessingOrder) break;
        BaseEffect* fx = effects.GetEffect(id).get();
        if (fx == nullptr || fx->ShouldSkip() || !fx->IsEnabled) continue;
        bool reads = false;
        switch (fx->Type) {
            case ar::EffectType::BufferMix: {
                const auto& p = static_cast<BufferMixEffectInfo*>(fx)->Parameter;
                for (uint32_t k = 0; k < std::min<uint32_t>(p.mixes_count, 24); k++) reads = reads || (p.volumes[k] != 0.0f && p.input[k] < kDry);
                break;
            }
            case ar::EffectType::AuxiliaryBuffer:
                if (final_mix && aux_bypass()) break;   // [audio] positional_aux_bypass (on by default): the bus skips the final mix's aux
                [[fallthrough]];
            case ar::EffectType::CaptureBuffer: {
                const auto& p = static_cast<AuxiliaryBufferEffectInfo*>(fx)->Parameter;   // both are RingEffect with this parameter
                reads = any_dry(p.input, std::min<uint32_t>(p.channel_count, 24));
                break;
            }
            case ar::EffectType::Delay: reads = any_dry(static_cast<DelayEffectInfo*>(fx)->Parameter.input, std::min<uint32_t>(static_cast<DelayEffectInfo*>(fx)->Parameter.channel_count, 6)); break;
            case ar::EffectType::Reverb: reads = any_dry(static_cast<ReverbEffectInfo*>(fx)->Parameter.input, std::min<uint32_t>(static_cast<ReverbEffectInfo*>(fx)->Parameter.channel_count, 6)); break;
            case ar::EffectType::Reverb3d: reads = any_dry(static_cast<Reverb3dEffectInfo*>(fx)->Parameter.input, std::min<uint32_t>(static_cast<Reverb3dEffectInfo*>(fx)->Parameter.channel_count, 6)); break;
            case ar::EffectType::BiquadFilter: reads = any_dry(static_cast<BiquadFilterEffectInfo*>(fx)->Parameter.input, std::min<uint32_t>(static_cast<BiquadFilterEffectInfo*>(fx)->Parameter.channel_count, 6)); break;
            case ar::EffectType::Limiter:
                if (!final_mix) reads = any_dry(static_cast<LimiterEffectInfo*>(fx)->Parameter.input, std::min<uint32_t>(static_cast<LimiterEffectInfo*>(fx)->Parameter.channel_count, 6));
                break;
            case ar::EffectType::Compressor:
                if (!final_mix) reads = any_dry(static_cast<CompressorEffectInfo*>(fx)->Parameter.input, std::min<uint32_t>(static_cast<CompressorEffectInfo*>(fx)->Parameter.channel_count, 6));
                break;
            default: reads = true; break;   // a type we don't know the inputs of: don't bypass it
        }
        if (reads) return static_cast<int32_t>(fx->Type);
    }
    return -1;
}

const char* layout_name(uint32_t layout) {
    return layout == kBusChannels ? "Windows spatial audio, the 7.1.4 bed (12 channels)"
           : layout == 6          ? "the device's 5.1 channels"
                                  : "the device's stereo channels";
}

}  // namespace

Mode mode() {
    static const Mode m = read_mode();
    return m;
}

bool enabled() { return mode() != Mode::Off; }

float height() {
    static const float h = static_cast<float>(std::clamp(nxrt::config_get_double("audio", "positional_height", 0.6), 0.0, 1.0));
    return h;
}

bool aux_bypass() {
    static const bool on = [] {
        // On by default (Kai, Dec 13 2026): in this game every 3D voice reaches a final mix whose aux reads all six buffers, so without
        // the bypass nothing is panned; that aux measured as a bit-exact pass-through 5 frames later, which the bus waits out.
        const bool v = nxrt::config_get_bool("audio", "positional_aux_bypass", true);
        if (mode() == Mode::Pan) AN_LOG_I("audio", "[audio] positional_aux_bypass = %d: panned voices %s an aux effect on the final mix", v ? 1 : 0, v ? "skip" : "keep");
        return v;
    }();
    return on;
}

bool test_orbit() {
    static const bool on = [] {
        std::string v = nxrt::config_get_str("audio", "positional_test", "off");
        for (char& ch : v) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        const bool o = v == "orbit";
        if (!o && v != "off" && !v.empty()) AN_LOG_W("audio", "[audio] positional_test = %s: unknown (off or orbit), off", v.c_str());
        if (o) AN_LOG_I("audio", "[audio] positional_test = orbit: a test tone tours the speakers (with positional = true)");
        return o;
    }();
    return on;
}

bool camera() {
    static const bool on = nxrt::config_get_bool("audio", "positional_camera", false);
    return on;
}

namespace {
std::atomic<float> g_cam_pitch{0.0f}, g_lis_pitch{0.0f}, g_yaw{0.0f};
std::atomic<int64_t> g_view_ms{0};   // 0: no camera seen
}  // namespace

bool view(View& out) {
    const int64_t t = g_view_ms.load(std::memory_order_acquire);
    if (t == 0) return false;
    out.cam_pitch = g_cam_pitch.load(std::memory_order_relaxed);
    out.lis_pitch = g_lis_pitch.load(std::memory_order_relaxed);
    out.yaw = g_yaw.load(std::memory_order_relaxed);
    out.age_ms = now_ms() - t;
    return true;
}

bool get(uint32_t id, Report& out) {
    if (id >= kMaxVoices) return false;
    const Slot& s = g_slots[id];
    const uint32_t a = s.seq.load(std::memory_order_acquire);
    if (a == 0 || (a & 1)) return false;
    out.node_id = s.node_id.load(std::memory_order_relaxed);
    out.x = s.x.load(std::memory_order_relaxed);
    out.y = s.y.load(std::memory_order_relaxed);
    out.z = s.z.load(std::memory_order_relaxed);
    const int64_t ms = s.ms.load(std::memory_order_relaxed);
    out.kind = s.kind.load(std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_acquire);
    if (s.seq.load(std::memory_order_relaxed) != a) return false;
    out.age_ms = now_ms() - ms;
    return true;
}

void log_status(VoiceContext& voices, int64_t& next_ms) {
    const int64_t now = now_ms();
    if (now < next_ms) return;
    next_ms = now + 2000;
    unsigned in_use = 0, reported = 0, matched = 0, stale = 0, shown = 0, by_kind[3] = {};
    char samples[3][256] = {};
    for (uint32_t i = 0; i < voices.GetCount(); i++) {
        VoiceInfo& v = voices.GetState(static_cast<int32_t>(i));
        if (!v.InUse) continue;
        in_use++;
        Report r;
        if (v.Id < 0 || !get(static_cast<uint32_t>(v.Id), r) || r.age_ms > 1000) continue;   // a 3D report from the last second
        reported++;
        if (r.node_id != static_cast<uint32_t>(v.NodeId)) {
            stale++;
            continue;
        }
        if (v.PlayState != ar::server::PlayState::Started) continue;
        matched++;
        by_kind[r.kind < 3 ? r.kind : 0]++;
        if (shown < 3) {
            char mix[160] = "splitter";
            if (v.SplitterId == ar::Constants::UnusedSplitterId && v.ChannelsCount >= 1) {
                const auto& m = voices.GetChannelResource(v.ChannelResourceIds[0]).Mix;
                std::snprintf(mix, sizeof mix, "mix %.3f %.3f %.3f %.3f %.3f %.3f", m[0], m[1], m[2], m[3], m[4], m[5]);
            }
            std::snprintf(samples[shown], sizeof samples[shown], " | id %d (%.1f, %.1f, %.1f) age %lld ms dest %d %s", v.Id, r.x, r.y,
                          r.z, static_cast<long long>(r.age_ms), v.MixId, mix);
            shown++;
        }
    }
    AN_LOG_I("audio",
             "positional: voices in use %u, with a 3D report %u: matched and playing %u (wave sounds %u, sequence %u, stream %u), stale (node id "
             "differs) %u%s%s%s",
             in_use, reported, matched, by_kind[0], by_kind[1], by_kind[2], stale, samples[0], samples[1], samples[2]);
}

void pan(uint32_t channels, float x, float y, float z, float height, float* gains) {
    for (uint32_t k = 0; k < channels; k++) gains[k] = 0.0f;
    const float horiz = std::sqrt(x * x + z * z);
    const float dist = std::sqrt(horiz * horiz + y * y);
    const float az = dist > 1e-4f ? std::atan2(x, -z) / kDeg : 0.0f;
    const float el = dist > 1e-4f ? std::atan2(y, horiz) / kDeg * height : 0.0f;
    const float spread = std::clamp(1.0f - dist / kNear, 0.0f, 1.0f);   // 1 at the listener, 0 from kNear out
    float dir[kBusChannels] = {};
    uint32_t ear = 0;   // ear-level speakers (the spread's share)
    if (channels == kBusChannels) {
        const float top = std::clamp(el / 45.0f, 0.0f, 1.0f) * (kPi / 2);
        ring(kRing12, az, std::cos(top), dir);
        float tops[kBusChannels] = {};
        ring(kTop12, az, 1.0f, tops);
        // past 45 degrees up the top ring's energy spreads toward all four (straight overhead: even), so overhead isn't "front"
        const float w = std::clamp((el - 45.0f) / 45.0f, 0.0f, 1.0f), st = std::sin(top);
        for (uint32_t k = 8; k < kBusChannels; k++) dir[k] = st * std::sqrt((1.0f - w) * tops[k] * tops[k] + w * 0.25f);
        ear = 7;
    } else if (channels == 6) {
        ring(kRing6, az, 1.0f, dir);
        ear = 5;
    } else if (channels == 2) {
        float a = az;   // behind folds to the front (stereo has no rear), then the pair at +-30
        if (a > 90.0f) a = 180.0f - a;
        if (a < -90.0f) a = -180.0f - a;
        const float t = (std::clamp(a, -30.0f, 30.0f) + 30.0f) / 60.0f * (kPi / 2);
        dir[0] = std::cos(t), dir[1] = std::sin(t);
        ear = 2;
    } else {
        return;
    }
    for (uint32_t k = 0; k < channels; k++) {
        if (k == 3 && channels != 2) continue;   // LFE
        const bool is_ear = channels != kBusChannels || k < 8;
        const float e = (1.0f - spread) * dir[k] * dir[k] + (is_ear ? spread / static_cast<float>(ear) : 0.0f);
        gains[k] = std::sqrt(e);
    }
}

Mixer::Mixer(int32_t session, uint32_t voice_count, uint32_t bus_index, float* bus, uint32_t samples)
    : session_(session), bus_index_(bus_index), samples_(samples), bus_(bus), chans_(voice_count), bus_state_(voice_count) {}

void Mixer::begin_frame(uint32_t layout) {
    layout_ = layout == kBusChannels || layout == 6 || layout == 2 ? layout : 0;
    out_layout_ = layout_;
    frame_++;
    panned_now_ = 0;
}

const Mixer::Route& Mixer::route_for(int32_t mix_id, MixContext& mixes, EffectContext& effects) {
    if (mix_id < 0 || static_cast<uint32_t>(mix_id) >= mixes.GetCount()) {
        bad_.why = "no such mix", bad_.why_mix = mix_id;
        return bad_;
    }
    if (routes_.size() != mixes.GetCount()) {
        routes_.assign(mixes.GetCount(), Route{});
        route_logged_.assign(mixes.GetCount(), false);
    }
    Route& r = routes_[static_cast<size_t>(mix_id)];
    if (r.frame == frame_) return r;
    const char* was = r.why;
    const bool had = r.frame != ~0ull;
    r = Route{};
    r.frame = frame_;
    float gain = 1.0f;
    // the route so far: dry buffer i of the voice's mix -> buffer j of the current mix (every buffer: the game routes them all onward)
    constexpr uint32_t kBufs = ar::Constants::MixBufferCountMax;
    float mat[kDry][kBufs] = {};
    for (uint32_t i = 0; i < kDry; i++) mat[i][i] = 1.0f;
    int32_t id = mix_id;
    for (int hop = 0; r.why == nullptr; hop++) {
        r.why_mix = id;
        if (hop > 16) {
            r.why = "the route loops";
            break;
        }
        MixInfo& m = mixes.GetState(id);
        const bool fin = m.MixId == ar::Constants::FinalMixId;
        if (!m.IsUsed) {
            r.why = "a mix on the route isn't in use";
            break;
        }
        if (m.BufferCount < kDry) {
            r.why = "a mix on the route has fewer than 6 buffers";
            break;
        }
        const int32_t t = dry_effect(m, effects, fin);
        if (t >= 0) {
            r.why = "an effect reads the first six buffers";
            r.why_type = t;
            break;
        }
        if (fin) {
            gain *= m.Volume;
            for (auto& row : mat)
                for (float& v : row) v *= m.Volume;
            break;
        }
        if (m.DestinationMixId == ar::Constants::UnusedMixId || m.DestinationMixId < 0 ||
            static_cast<uint32_t>(m.DestinationMixId) >= mixes.GetCount()) {
            r.why = m.DestinationSplitterId != ar::Constants::UnusedSplitterId ? "a mix on the route sends through a splitter" : "a mix on the route sends nowhere";
            break;
        }
        const MixInfo& dst = mixes.GetState(m.DestinationMixId);
        float row = 0.0f;   // buffer 0's power gain into the next mix (the sends' matrix row)
        for (uint32_t db = 0; db < dst.BufferCount; db++) {
            const float v = m.Volume * m.GetMixBufferVolume(0, static_cast<int32_t>(db));
            row += v * v;
        }
        gain *= std::sqrt(row);
        float next[kDry][kBufs] = {};
        for (uint32_t i = 0; i < kDry; i++)
            for (uint32_t k = 0; k < kBufs && k < m.BufferCount; k++) {
                if (mat[i][k] == 0.0f) continue;
                for (uint32_t j = 0; j < kBufs && j < dst.BufferCount; j++)
                    next[i][j] += mat[i][k] * m.Volume * m.GetMixBufferVolume(static_cast<int32_t>(k), static_cast<int32_t>(j));
            }
        std::memcpy(mat, next, sizeof mat);
        id = m.DestinationMixId;
    }
    r.gain = gain;
    for (uint32_t i = 0; i < kDry; i++)   // the final mix's first six buffers are what the device plays
        for (uint32_t j = 0; j < kDry; j++) r.m[i][j] = mat[i][j];
    if (!route_logged_[static_cast<size_t>(mix_id)] || (had && was != r.why)) {
        route_logged_[static_cast<size_t>(mix_id)] = true;
        if (r.why == nullptr) {
            char rows[160] = "";
            for (uint32_t i = 0, o = 0; i < kDry && o < sizeof rows; i++) {   // each dry buffer's power gain to the device, as amplitude
                float pw = 0.0f;
                for (uint32_t j = 0; j < kDry; j++) pw += r.m[i][j] * r.m[i][j];
                o += static_cast<uint32_t>(std::snprintf(rows + o, sizeof rows - o, " %.3f", std::sqrt(pw)));
            }
            AN_LOG_I("audio", "positional: session %d: 3D voices into mix %d: panned, dry gain to the device %.3f (each buffer:%s)", session_, mix_id,
                     r.gain, rows);
        }
        else
            AN_LOG_I("audio", "positional: session %d: 3D voices into mix %d: left to the game's mix: %s (mix %d%s%s)", session_, mix_id, r.why,
                     r.why_mix, r.why_type >= 0 ? ", " : "", r.why_type >= 0 ? effect_name(r.why_type) : "");
    }
    return r;
}

void Mixer::skip(const Route& r) {
    for (Skip& s : skips_) {
        if (s.why == r.why && s.mix == r.why_mix && s.type == r.why_type) {
            s.n++;
            return;
        }
        if (s.why == nullptr) {
            s.why = r.why, s.mix = r.why_mix, s.type = r.why_type, s.n = 1;
            return;
        }
    }
    skips_other_++;
}

void Mixer::plan(const VoiceInfo& v, int32_t resource, const VoiceChannelResource& res, MixContext& mixes, EffectContext& effects, Plan& p) {
    p = Plan{};
    if (resource < 0 || static_cast<size_t>(resource) >= chans_.size()) return;
    Chan& c = chans_[static_cast<size_t>(resource)];
    if (c.node != v.NodeId) {
        if (c.was) leave(static_cast<size_t>(resource));   // the slot's previous voice left the bus without a ramp
        c = Chan{};
        c.node = v.NodeId;
    }
    c.seen = frame_;
    bool want = false;
    float g[kBusChannels] = {};
    Report r;
    if (layout_ != 0 && v.Id >= 0 && get(static_cast<uint32_t>(v.Id), r)) {
        if (r.node_id != static_cast<uint32_t>(v.NodeId)) {
            stale_++;
        } else if (r.age_ms > kMaxAgeMs) {
            old_++;
        } else if (v.PlayState != ar::server::PlayState::Started) {
            not_playing_++;
        } else {
            const Route& rt = route_for(v.MixId, mixes, effects);
            if (rt.why != nullptr) {
                skip(rt);
            } else {
                // the voice's loudness as the game's mix would play it: its dry gains through the route's matrix, each final buffer
                // summed in amplitude (what the device gets), then in power (so a direction the game sends to a quieter buffer, a surround
                // turned down, stays as quiet on the bus)
                float level = 0.0f;
                for (uint32_t j = 0; j < kDry; j++) {
                    float a = 0.0f;
                    for (uint32_t i = 0; i < kDry; i++) a += res.Mix[i] * rt.m[i][j];
                    level += a * a;
                }
                level = std::sqrt(level);
                View vw;
                if (camera() && view(vw) && vw.age_ms <= 1000 && std::fabs(vw.yaw) <= 45.0f) {   // turned further: about x is wrong
                    // the camera looks `down` degrees further down than the listener: turn the sound about the listener's x axis by
                    // as much, so a sound in the middle of the screen is ahead at ear level and one at the top of the screen is up
                    const float down = (vw.lis_pitch - vw.cam_pitch) * kDeg, cs = std::cos(down), sn = std::sin(down);
                    const float y = r.y * cs - r.z * sn, z = r.y * sn + r.z * cs;
                    r.y = y, r.z = z;
                }
                const float el = std::atan2(r.y, std::sqrt(r.x * r.x + r.z * r.z)) / kDeg;
                if (el > 20.0f) high_++;
                max_el_ = std::max(max_el_, el);
                if (level > 0.0f) {
                    pan(layout_, r.x, r.y, r.z, height(), g);
                    for (uint32_t k = 0; k < layout_; k++) g[k] *= level;
                }
                want = true;
                panned_now_++;
                panned_kind_[r.kind < 3 ? r.kind : 0]++;
            }
        }
    }
    if (!want && !c.was) return;   // not on the bus now or last frame: the game's mix as it is
    const bool same = c.was && c.layout == layout_;
    if (c.was && !same) leave(static_cast<size_t>(resource));   // the layout changed: the old layout's bus gains stop (rare: device changes)
    p.dry = kDry;
    p.zero_now = want;
    p.zero_before = same;   // after a layout change the game's ramp starts from its own gains: a crossfade, not a gap
    p.channels = layout_;
    p.bus = bus_index_;
    for (uint32_t k = 0; k < layout_; k++) {
        p.v0[k] = same ? c.g[k] : 0.0f;
        p.v1[k] = g[k];
    }
    c.was = want;
    c.layout = layout_;
    std::memcpy(c.g, g, sizeof c.g);
}

void Mixer::leave(size_t resource) {
    Chan& c = chans_[resource];
    ar::VoiceState& st = bus_state_[resource];
    if (c.layout == out_layout_)   // samples of another layout don't belong on this bus
        for (uint32_t k = 0; k < c.layout && k < kBusChannels; k++) depop_[k] += st.last_samples[k];
    for (float& s : st.last_samples) s = 0.0f;
    c.was = false;
}

void Mixer::aux_probe(uint32_t buffer, const float* send, const float* ret, uint32_t samples) {
    if (buffer >= kDry || samples != samples_) return;
    AuxStat& a = aux_[buffer];
    if (a.last_frame == frame_) return;
    a.last_frame = frame_;
    probe_frame_ = frame_;
    if (a.history.size() != static_cast<size_t>(kAuxLags) * samples) a.history.assign(static_cast<size_t>(kAuxLags) * samples, 0.0f);
    std::memmove(a.history.data() + samples, a.history.data(), sizeof(float) * samples * (kAuxLags - 1));   // newest frame first
    std::memcpy(a.history.data(), send, sizeof(float) * samples);
    for (uint32_t s = 0; s < samples; s++) {
        a.send += static_cast<double>(send[s]) * send[s];
        a.ret += static_cast<double>(ret[s]) * ret[s];
    }
    for (uint32_t lag = 0; lag < kAuxLags; lag++) {
        const float* old = a.history.data() + static_cast<size_t>(lag) * samples;
        double d = 0;
        for (uint32_t s = 0; s < samples; s++) {
            const double e = static_cast<double>(ret[s]) - old[s];
            d += e * e;
        }
        a.diff[lag] += d;
    }
    a.frames++;
}

// Every 10 s: per final-mix buffer the aux reads, send and return RMS (dBFS) and the return minus the send at the delay (in frames)
// where they differ least, relative to the send (dB): very low = the aux passes the sound through.
void Mixer::log_aux() {
    std::string line;
    char buf[160];
    for (uint32_t b = 0; b < kDry; b++) {
        AuxStat& a = aux_[b];
        if (a.frames == 0) continue;
        const double n = static_cast<double>(a.frames) * samples_;
        uint32_t best = 0;
        for (uint32_t lag = 1; lag < kAuxLags; lag++)
            if (a.diff[lag] < a.diff[best]) best = lag;
        auto db = [](double power) { return power > 0 ? 10.0 * std::log10(power) : -999.0; };
        std::snprintf(buf, sizeof buf, " | buffer %u: send %.1f dBFS, return %.1f dBFS, return-send %.1f dB at %u frames (0 frames: %.1f dB)", b,
                      db(a.send / n / (32768.0 * 32768.0)), db(a.ret / n / (32768.0 * 32768.0)), a.send > 0 ? db(a.diff[best] / a.send) : -999.0,
                      best, a.send > 0 ? db(a.diff[0] / a.send) : -999.0);
        line += buf;
        a.send = a.ret = 0;
        for (double& d : a.diff) d = 0;
        a.frames = 0;
    }
    if (!line.empty()) AN_LOG_I("audio", "positional: session %d: the final mix's aux over 10 s%s", session_, line.c_str());
}

void Mixer::end_frame() {
    for (size_t i = 0; i < chans_.size(); i++)   // voices on the bus last frame that plan didn't see now (stopped, paused, dropped)
        if (chans_[i].was && chans_[i].seen != frame_) leave(i);
    {
        const int64_t t = now_ms();
        if (next_aux_log_ms_ == 0) next_aux_log_ms_ = t + 10000;
        if (t >= next_aux_log_ms_) {
            next_aux_log_ms_ = t + 10000;
            log_aux();
        }
    }
    frames_++;
    panned_ += panned_now_;
    panned_max_ = std::max(panned_max_, panned_now_);
    if (layout_ != 0 && layout_ != logged_layout_) {
        logged_layout_ = layout_;
        AN_LOG_I("audio", "positional: session %d: panning on, output %s", session_, layout_name(layout_));
    }
    const int64_t now = now_ms();
    if (next_log_ms_ == 0) next_log_ms_ = now + 10000;
    if (now < next_log_ms_) return;
    next_log_ms_ = now + 10000;
    if (panned_ == 0 && stale_ == 0 && old_ == 0 && not_playing_ == 0 && skips_[0].why == nullptr && dropped_out_ == 0) {
        frames_ = high_ = 0;   // nothing 3D in these 10 s (menus, loading): no line
        panned_kind_[0] = panned_kind_[1] = panned_kind_[2] = 0;
        ear_energy_ = top_energy_ = 0;
        level_samples_ = 0;
        max_el_ = -90.0f;
        return;
    }
    const double f = frames_ ? static_cast<double>(frames_) : 1.0;
    char lv[160];
    if (out_layout_ == kBusChannels && level_samples_ > 0) {
        const double n = static_cast<double>(level_samples_) * 32768.0 * 32768.0;
        auto db = [](double p) { return p > 0 ? 10.0 * std::log10(p) : -999.0; };
        std::snprintf(lv, sizeof lv, "; bus level (each speaker's mean) ear-level 7 %.1f dBFS, top 4 %.1f dBFS, top share of the bus %.1f%%",
                      db(ear_energy_ / n / 7), db(top_energy_ / n / 4),
                      ear_energy_ + top_energy_ > 0 ? 100.0 * top_energy_ / (ear_energy_ + top_energy_) : 0.0);
    } else {
        std::snprintf(lv, sizeof lv, "; no top speakers in this layout");
    }
    ear_energy_ = top_energy_ = 0;
    level_samples_ = 0;
    std::string cam = lv;
    cam += "; camera: none seen";
    View vw;
    if (view(vw)) {
        char cb[192];
        std::snprintf(cb, sizeof cb, "; camera tilt %.1f, listener tilt %.1f, camera turned %.1f from the listener (degrees, %lld ms ago)%s",
                      vw.cam_pitch, vw.lis_pitch, vw.yaw, static_cast<long long>(vw.age_ms), camera() ? "" : ", not used (positional_camera = false)");
        cam = lv;
        cam += cb;
    }
    std::string why;
    char buf[192];
    for (const Skip& s : skips_) {
        if (s.why == nullptr) break;
        std::snprintf(buf, sizeof buf, ", %s (mix %d%s%s) %.1f", s.why, s.mix, s.type >= 0 ? ", " : "", s.type >= 0 ? effect_name(s.type) : "",
                      static_cast<double>(s.n) / f);
        why += buf;
    }
    if (skips_other_) {
        std::snprintf(buf, sizeof buf, ", other routes %.1f", static_cast<double>(skips_other_) / f);
        why += buf;
    }
    AN_LOG_I("audio",
             "positional: session %d, %llu frames: voice channels panned per frame %.1f (most %u; wave sounds %.1f, sequence %.1f, stream %.1f); bus peak %.1f dBFS, limiter lowest gain %.2f; "
             "not panned, per frame: stale report %.1f, report older than %lld ms %.1f, not playing %.1f%s; bus frames the output dropped %llu; "
             "panned more than 20 degrees up, per frame %.2f, highest %.0f degrees%s",
             session_, static_cast<unsigned long long>(frames_), static_cast<double>(panned_) / f, panned_max_,
             static_cast<double>(panned_kind_[0]) / f, static_cast<double>(panned_kind_[1]) / f, static_cast<double>(panned_kind_[2]) / f,
             peak_ > 0.0f ? 20.0 * std::log10(peak_ / 32768.0) : -999.0, limit_min_, static_cast<double>(stale_) / f,
             static_cast<long long>(kMaxAgeMs), static_cast<double>(old_) / f, static_cast<double>(not_playing_) / f, why.c_str(),
             static_cast<unsigned long long>(dropped_out_), static_cast<double>(high_) / f, panned_ ? static_cast<double>(max_el_) : 0.0,
             cam.c_str());
    frames_ = panned_ = stale_ = old_ = not_playing_ = dropped_out_ = skips_other_ = high_ = 0;
    panned_kind_[0] = panned_kind_[1] = panned_kind_[2] = 0;
    max_el_ = -90.0f;
    panned_max_ = 0;
    peak_ = 0.0f, limit_min_ = 1.0f;
    skips_ = {};
}

void Mixer::out(const float** inputs, uint32_t count, uint32_t samples, ar::IHardwareDevice& dev) {
    const uint32_t layout = out_layout_;
    if (layout == 0 || samples != samples_) {
        delay_layout_ = 0;   // a frame the bus missed: its delay ring starts again from silence
        return;
    }
    const bool bed = layout == kBusChannels;
    const float* bus[kBusChannels];
    for (uint32_t k = 0; k < layout; k++) bus[k] = bus_ + static_cast<size_t>(k) * samples;
    float bus_peak = 0.0f;
    for (uint32_t k = 0; k < layout; k++)
        for (uint32_t s = 0; s < samples; s++) bus_peak = std::max(bus_peak, std::fabs(bus[k][s]));
    if (session_ == 0 && test_orbit()) test_tone(layout, samples);
    for (uint32_t k = 0; k < layout; k++)   // voices that left the bus without a ramp: their last samples fade out (the game's depop)
        if (depop_[k] != 0.0f) depop_[k] = depop_fade(bus_ + static_cast<size_t>(k) * samples, depop_[k], 0.962189f, static_cast<int32_t>(samples));
    for (uint32_t k = layout; k < kBusChannels; k++) depop_[k] = 0.0f;
    if (aux_bypass()) delay_bus(layout, samples);
    for (uint32_t k = 0; k < layout; k++)
        for (uint32_t s = 0; s < samples; s++) {
            const float v = bus[k][s];
            bus_peak = std::max(bus_peak, std::fabs(v));
            if (k != 3 || !bed) (bed && k >= 8 ? top_energy_ : ear_energy_) += static_cast<double>(v) * v;   // the LFE gets no bus
        }
    level_samples_ += samples;
    peak_ = std::max(peak_, bus_peak);
    if (bus_peak == 0.0f && limit_gain_ == 1.0f) {   // nothing on the bus: the game's frame as it is
        if (bed && !dev.AppendPositional(bus, layout, samples)) dropped_out_++;
        return;
    }

    // The limiter turns down the bus only (the game's own channels stay as the game made them): the most it can keep, frame by frame,
    // so that no output channel the device plays goes past the ceiling where the bus is what pushes it there. On the bed the game's 5.1
    // sits on FL FR FC LFE SL SR (as the spatial sink plays it); a stereo device plays only the first two (the down-mix wrote them).
    static constexpr uint32_t kGameOnBed[6] = {0, 1, 2, 3, 6, 7};
    const uint32_t game = std::min<uint32_t>(count, 6);
    const uint32_t played = bed ? game : std::min<uint32_t>(game, dev.GetChannelCount());
    float target = 1.0f;
    for (uint32_t s = 0; s < samples; s++) {
        float g[kBusChannels] = {}, b[kBusChannels] = {};
        for (uint32_t k = 0; k < layout; k++) b[k] = bus[k][s];
        for (uint32_t c = 0; c < played; c++) g[bed ? kGameOnBed[c] : c] = inputs[c][s];
        for (uint32_t k = 0; k < kBusChannels; k++) {
            const float ab = std::fabs(b[k]);
            if (ab == 0.0f || std::fabs(g[k] + b[k]) <= kCeiling) continue;
            // the bus gain that brings |game + gain * bus| to the ceiling (none when the game alone is past it and the bus adds to it)
            const float room = (g[k] * b[k] >= 0.0f ? kCeiling - std::fabs(g[k]) : kCeiling + std::fabs(g[k])) / ab;
            target = std::min(target, std::max(room, 0.0f));
        }
    }
    target = std::max(target, 0.25f);   // at most -12 dB: past that the game's own mix is clipping anyway
    const float g0 = limit_gain_;
    const bool attack = target < g0;
    const float g1 = attack ? target : std::min(target, g0 + (1.0f - g0) * kRelease);
    limit_gain_ = g1;
    limit_min_ = std::min(limit_min_, g1);
    // attack: the whole frame at the new gain (no overshoot inside it); release: a ramp
    const float start = attack ? g1 : g0, step = attack ? 0.0f : (g1 - g0) / static_cast<float>(samples);

    const uint32_t copies = bed ? layout : std::min(game, layout);
    scratch_.resize(static_cast<size_t>(copies) * samples);
    if (!bed) {   // the game's channels with the bus added, into our copies
        for (uint32_t c = 0; c < copies; c++) {
            float* o = scratch_.data() + static_cast<size_t>(c) * samples;
            for (uint32_t s = 0; s < samples; s++) o[s] = inputs[c][s] + bus[c][s] * (start + step * static_cast<float>(s));
            inputs[c] = o;
        }
        return;
    }
    const float* scaled[kBusChannels];
    for (uint32_t k = 0; k < layout; k++) {
        float* o = scratch_.data() + static_cast<size_t>(k) * samples;
        for (uint32_t s = 0; s < samples; s++) o[s] = bus[k][s] * (start + step * static_cast<float>(s));
        scaled[k] = o;
    }
    if (!dev.AppendPositional(scaled, layout, samples)) dropped_out_++;
}

void Mixer::delay_bus(uint32_t layout, uint32_t samples) {
    // decide the delay from what the aux probe gathered so far in this 10 s window (all buffers together), every 200 of its frames
    uint64_t frames = 0;
    double send = 0, diff[kAuxLags] = {};
    for (const AuxStat& a : aux_) {
        frames = std::max(frames, a.frames);
        send += a.send;
        for (uint32_t l = 0; l < kAuxLags; l++) diff[l] += a.diff[l];
    }
    if (frames < delay_checked_) {   // the 10 s log started a new window: its first check needs a second one to agree
        delay_checked_ = 0;
        delay_seen_ = -1;
    }
    if (frames >= delay_checked_ + 200 && send <= 0) delay_seen_ = -1;   // silence: nothing to agree with
    if (frames >= delay_checked_ + 200 && send > 0) {
        delay_checked_ = frames;
        uint32_t best = 0;
        for (uint32_t l = 1; l < kAuxLags; l++)
            if (diff[l] < diff[best]) best = l;
        const bool found = diff[best] <= send * 1e-3;   // within -30 dB: the aux hands back the send `best` frames later
        const bool agreed = found && static_cast<int32_t>(best) == delay_seen_;
        delay_seen_ = found ? static_cast<int32_t>(best) : -1;
        if (agreed && best != delay_target_) {
            delay_target_ = best;
            AN_LOG_I("audio", "positional: session %d: the bus waits %u frames (%.0f ms) to line up with the final mix's aux", session_, best,
                     best * 1000.0 * samples / 48000.0);
        }
    }
    if (delay_target_ != 0 && frame_ > probe_frame_ + 200) {   // the aux is gone (a scene without it): nothing to line up with
        delay_target_ = 0;
        delay_seen_ = -1;
        AN_LOG_I("audio", "positional: session %d: the final mix's aux stopped: the bus no longer waits", session_);
    }
    const size_t frame = static_cast<size_t>(samples);
    if (delay_layout_ != layout || delay_ring_.size() != static_cast<size_t>(kBusChannels) * kAuxLags * frame) {
        delay_ring_.assign(static_cast<size_t>(kBusChannels) * kAuxLags * frame, 0.0f);   // a new layout starts from silence
        delay_layout_ = layout;
        delay_write_ = 0;
    }
    const uint32_t w = delay_write_, from = (w + kAuxLags - delay_) % kAuxLags, to = (w + kAuxLags - delay_target_) % kAuxLags;
    for (uint32_t k = 0; k < layout; k++) {
        float* b = bus_ + k * frame;
        float* ring = delay_ring_.data() + static_cast<size_t>(k) * kAuxLags * frame;
        std::memcpy(ring + w * frame, b, sizeof(float) * frame);   // always kept, so a new delay starts with real history
        if (delay_ == 0 && delay_target_ == 0) continue;
        const float* x = ring + from * frame;
        const float* y = ring + to * frame;
        if (from == to) {
            std::memcpy(b, x, sizeof(float) * frame);
        } else {   // the delay changed: one frame's crossfade from the old to the new
            for (uint32_t s = 0; s < samples; s++) {
                const float f = (static_cast<float>(s) + 0.5f) / static_cast<float>(samples);
                b[s] = x[s] + (y[s] - x[s]) * f;
            }
        }
    }
    delay_ = delay_target_;
    delay_write_ = (w + 1) % kAuxLags;
}

void Mixer::test_tone(uint32_t layout, uint32_t samples) {
    constexpr uint64_t kRate = 48000, kPulse = kRate / 2, kOn = kRate * 3 / 10, kFade = kRate / 200;   // 0.5 s pulse slot, 0.3 s on, 5 ms ramps
    constexpr uint64_t kStepLen = 2 * kPulse, kSteps = 17, kCircle = 12 * kRate, kTour = kSteps * kStepLen + kCircle;
    constexpr float kAmp = 3277.0f;   // -20 dBFS peak in 16-bit scale
    static const float kAz[8] = {0, 45, 90, 135, 180, -135, -90, -45};
    static const char* const kName[8] = {"front", "front-right", "right", "back-right", "back", "back-left", "left", "front-left"};
    const uint64_t t = test_pos_ % kTour;
    const int32_t step = t < kSteps * kStepLen ? static_cast<int32_t>(t / kStepLen) : static_cast<int32_t>(kSteps);
    float az = 0.0f, el = 0.0f;
    if (step < 8) az = kAz[step];
    else if (step < 16) az = kAz[step - 8], el = 45.0f;
    else if (step == 16) el = 90.0f;
    else az = static_cast<float>(t - kSteps * kStepLen) / static_cast<float>(kCircle) * 360.0f, el = 30.0f;
    if (step != test_step_) {
        test_step_ = step;
        if (step < 16) AN_LOG_I("audio", "positional test: %s, azimuth %.0f elevation %.0f", kName[step % 8], az, el);
        else if (step == 16) AN_LOG_I("audio", "positional test: overhead, elevation 90");
        else AN_LOG_I("audio", "positional test: a slow circle clockwise from the front at elevation 30 (12 s)");
    }
    // the direction as a listener-space point 5 units out (past the close-sound spread), panned like a voice at full height
    const float a = az * kDeg, e = el * kDeg;
    float g[kBusChannels] = {};
    pan(layout, 5.0f * std::sin(a) * std::cos(e), 5.0f * std::sin(e), -5.0f * std::cos(a) * std::cos(e), 1.0f, g);
    for (uint32_t s = 0; s < samples; s++) {
        const uint64_t ts = (test_pos_ + s) % kTour;
        float env = 1.0f;   // the circle is one continuous tone; the steps pulse
        if (ts < kSteps * kStepLen) {
            const uint64_t in = ts % kPulse;
            env = in >= kOn ? 0.0f : in < kFade ? static_cast<float>(in) / kFade : in > kOn - kFade ? static_cast<float>(kOn - in) / kFade : 1.0f;
        }
        const float v = kAmp * env * static_cast<float>(std::sin(test_phase_));
        test_phase_ += 2.0 * 3.14159265358979 * 1000.0 / kRate;
        if (test_phase_ > 2.0 * 3.14159265358979) test_phase_ -= 2.0 * 3.14159265358979;
        const float f = static_cast<float>(s) / static_cast<float>(samples);
        for (uint32_t k = 0; k < layout; k++) bus_[static_cast<size_t>(k) * samples + s] += v * (test_g_[k] + (g[k] - test_g_[k]) * f);
    }
    std::memcpy(test_g_, g, sizeof g);
    test_pos_ += samples;
}

}  // namespace nxrt::audio_native::positional

namespace nxrt::audio {
bool positional_bed_wanted() {
    using namespace nxrt::audio_native;
    return positional::mode() == positional::Mode::Pan && renderer_mode() == RendererMode::Native;
}
}  // namespace nxrt::audio

extern "C" int nx_audio_pos3d_on(void) {   // only our renderer uses the reports: no walk under ryujinx or shadow
    using namespace nxrt::audio_native;
    return positional::enabled() && renderer_mode() == RendererMode::Native ? 1 : 0;
}

extern "C" void nx_audio_pos3d_view(float cam_x, float cam_y, float cam_z, float lis_x, float lis_y, float lis_z, int32_t cam_age_ms) {
    using namespace nxrt::audio_native::positional;
    if (cam_age_ms < 0) return;
    const float cl = std::sqrt(cam_x * cam_x + cam_y * cam_y + cam_z * cam_z), ll = std::sqrt(lis_x * lis_x + lis_y * lis_y + lis_z * lis_z);
    if (!(cl > 1e-6f) || !(ll > 1e-6f) || !std::isfinite(cl) || !std::isfinite(ll)) return;   // no camera yet, or a broken matrix
    const float cp = std::asin(std::clamp(cam_y / cl, -1.0f, 1.0f)) / kDeg, lp = std::asin(std::clamp(lis_y / ll, -1.0f, 1.0f)) / kDeg;
    float yaw = (std::atan2(cam_x, -cam_z) - std::atan2(lis_x, -lis_z)) / kDeg;   // world -z as heading 0 for both: only the difference counts
    if (yaw > 180.0f) yaw -= 360.0f;
    if (yaw < -180.0f) yaw += 360.0f;
    g_cam_pitch.store(cp, std::memory_order_relaxed);
    g_lis_pitch.store(lp, std::memory_order_relaxed);
    g_yaw.store(yaw, std::memory_order_relaxed);
    g_view_ms.store(now_ms() - cam_age_ms, std::memory_order_release);   // when the camera was last seen
}

extern "C" void nx_audio_pos3d_put(uint32_t id, uint32_t node_id, float x, float y, float z, uint32_t kind) {
    using namespace nxrt::audio_native::positional;
    if (id >= kMaxVoices) return;
    Slot& s = g_slots[id];
    uint32_t a = s.seq.load(std::memory_order_relaxed);
    if ((a & 1) || !s.seq.compare_exchange_strong(a, a + 1, std::memory_order_acquire)) return;   // another writer: skip this report
    std::atomic_thread_fence(std::memory_order_release);   // the odd count is seen before any field changes
    s.node_id.store(node_id, std::memory_order_relaxed);
    s.x.store(x, std::memory_order_relaxed);
    s.y.store(y, std::memory_order_relaxed);
    s.z.store(z, std::memory_order_relaxed);
    s.ms.store(now_ms(), std::memory_order_relaxed);
    s.kind.store(kind < 3 ? kind : 0, std::memory_order_relaxed);
    s.seq.store(a + 2, std::memory_order_release);
}
