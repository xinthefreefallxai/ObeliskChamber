// SPDX-License-Identifier: GPL-3.0-or-later
// [audio] positional (off by default): positional audio for the game's 3D sounds. The game side (game-build/fefw/src/fefw_hle.cpp, after
// nn::atk's per-frame sound update) reports, for each voice of a 3D sound, its nn::audio voice id (the slot our updater reads it into),
// the voice's node id and the sound's position in the listener's space, through the two exports below. This file keeps the latest report
// per voice id; the renderer matches it against the voice's NodeId, which the game changes each time it acquires a voice slot, so a report
// left from an earlier sound in the same slot is told apart.
//
// `positional = log`: only a debug line uses the reports (log_status: every 2 s, how many playing voices have a matching report); the
// game's audio is unchanged.
//
// `positional = true` (our renderer, 48 kHz sessions): we pan those voices ourselves (Mixer). For a playing voice with a fresh matching
// report whose destination mix leads to the final mix with no effect reading its first six buffers (route_for), the generator mixes the
// voice into our positional bus instead of into those six buffers: the bus channels get constant-power gains for the sound's direction
// (pan) times the voice's own level (the root of the sum of squares of the game's six gains, so the game's distance volume stays) times
// the route's gain to the device (the mixes' volumes and sends). The voice's other buffers of that mix (sends past the sixth) stay as the
// game set them. Going in and out of the bus crossfades over one frame. Nothing in the game's memory changes.
//
// The bus's layout follows the output: the 7.1.4 bed (12 channels, FL FR FC LFE BL BR SL SR TFL TFR TBL TBR) when the host sink takes it
// (the spatial sink with Windows spatial audio on: AudioSink::positional_channels), else the device's own channels (5.1 as FL FR FC LFE
// RL RR, or stereo), panned on that layout directly. At the device sink (Mixer::out) the bus is added to the game's channels, or handed
// to the device beside them for the bed. A limiter turns the bus down where the sum would pass -1 dBFS (the game's own final-mix limiter,
// if any, only sees the game's part); the game's channels themselves are never changed. A voice that leaves the bus without a ramp
// (stopped, paused, dropped) fades out of it as the game's depop fades voices out of its mixes.
#pragma once
#include <array>
#include <cstdint>
#include <vector>

#include "cmd.h"
#include "state.h"

extern "C" {
int nx_audio_pos3d_on(void);                                                        // [audio] positional log or true, read once
// a voice's latest position (ids >= kMaxVoices dropped); kind: 0 wave, 1 sequence, 2 stream sound
void nx_audio_pos3d_put(uint32_t id, uint32_t node_id, float x, float y, float z, uint32_t kind);
// the main camera's view direction and the listener's ahead, both in world space (camera 0, 0, 0: none seen yet), and how long ago the
// camera was last seen (ms, -1: never), with each report
void nx_audio_pos3d_view(float cam_x, float cam_y, float cam_z, float lis_x, float lis_y, float lis_z, int32_t cam_age_ms);
}

namespace nxrt::audio_native::positional {

inline constexpr uint32_t kMaxVoices = 1024;
inline constexpr uint32_t kBusChannels = 12;  // the 7.1.4 bed: FL FR FC LFE BL BR SL SR TFL TFR TBL TBR
inline constexpr uint32_t kDry = 6;           // the destination mix's buffers the bus replaces (the game's 5.1: FL FR FC LFE RL RR)

enum class Mode : uint8_t { Off, Log, Pan };
Mode mode();       // [audio] positional: false, log or true. Read once
bool enabled();    // mode() != Off: the game reports
float height();    // [audio] positional_height (0..1): how much of a sound's elevation the panner uses. Read once
bool aux_bypass(); // [audio] positional_aux_bypass (default true): the bus may skip an aux effect on the final mix. Read once
bool test_orbit(); // [audio] positional_test = orbit: a test tone tours the speakers on the bus (Mixer::test_tone). Read once
bool camera();     // [audio] positional_camera: sounds are turned by the camera's tilt against the listener's. Read once

// The camera against the listener (nx_audio_pos3d_view), in degrees: tilt up of each, and the camera's turn right of the listener.
struct View {
    float cam_pitch, lis_pitch, yaw;
    int64_t age_ms;
};
bool view(View& out);   // false: no camera seen yet

struct Report {
    uint32_t node_id;
    float x, y, z;       // listener space: x right, y up, -z ahead
    int64_t age_ms;      // since the game reported it
    uint32_t kind;       // 0 wave, 1 sequence, 2 stream sound
};

bool get(uint32_t id, Report& out);       // false: never reported, or being written at this moment
void log_status(VoiceContext& voices, int64_t& next_ms);   // positional = log: the 2 s debug line (inside a session's update; next_ms is
                                                           // that session's own, under its lock)

// Constant-power gains (sum of squares 1) for a sound at listener-space (x, y, z) on a layout of `channels` channels: 12 (the bed
// above), 6 (FL FR FC LFE RL RR at 0, +-30, +-110 degrees) or 2 (FL FR at +-30; sounds behind fold to the front). Pairwise between
// adjacent ear-level speakers by azimuth; on the bed, elevation (times `height`) moves energy to the top ring (all of it at 45 degrees,
// spreading evenly over the four top speakers toward 90 degrees);
// a sound nearer than about one unit spreads toward every ear-level speaker, so a sound passing through the listener doesn't jump.
// The LFE never gets any.
void pan(uint32_t channels, float x, float y, float z, float height, float* gains);

// What the generator does with one voice channel's mix this frame (Mixer::plan).
struct Plan {
    uint32_t dry = 0;              // the bus replaces the destination mix's buffers 0..dry-1 now or last frame (0: the game's mix as is)
    bool zero_now = false;         // the voice goes to the bus this frame: its gains to those buffers are 0
    bool zero_before = false;      // it went to the bus last frame: the ramp to those buffers starts from 0
    uint32_t channels = 0;         // bus ramps to emit (0: none)
    uint32_t bus = 0;              // the bus's first mix buffer
    float v0[kBusChannels] = {}, v1[kBusChannels] = {};   // each bus channel's ramp
};

// One session's panning (positional = true). The session's audio thread calls begin_frame, plan (from the generator), end_frame and,
// in the frame's render, out (from the device sink), one at a time.
class Mixer final : public PosSink {
  public:
    // `bus`: the session's bus buffers (kBusChannels of `samples` floats), mix buffer index `bus_index` on.
    Mixer(int32_t session, uint32_t voice_count, uint32_t bus_index, float* bus, uint32_t samples);
    virtual ~Mixer() = default;

    // The frame's output layout: the device's positional channel count, or its own channel count (2 or 6).
    void begin_frame(uint32_t layout);
    void plan(const VoiceInfo& v, int32_t resource, const VoiceChannelResource& res, MixContext& mixes, EffectContext& effects, Plan& p);
    // The bus ramps' last samples of one voice channel (Plan's resource): a voice that leaves the bus without a ramp (stopped, paused,
    // dropped) has them faded out on the bus, as the game's depop does for its mixes.
    ar::VoiceState* ramp_state(int32_t resource) { return &bus_state_[static_cast<size_t>(resource)]; }
    void end_frame();                                        // depop for voices gone from the bus; the 10 s log line
    void out(const float** inputs, uint32_t count, uint32_t samples, ar::IHardwareDevice& dev) override;
    void aux_probe(uint32_t buffer, const float* send, const float* ret, uint32_t samples) override;

  private:
    struct Chan {             // per voice channel resource
        int32_t node = -1;    // the voice's node id these belong to (another node: a new voice, the state starts over)
        bool was = false;     // went to the bus last frame
        uint64_t seen = 0;    // the frame plan last ran for it
        uint32_t layout = 0;
        float g[kBusChannels] = {};
    };
    struct Route {            // a destination mix's way to the final mix, worked out once per frame
        uint64_t frame = ~0ull;
        float gain = 0.0f;    // buffer 0's gain to the device (mix volumes and sends; the log line)
        float m[kDry][kDry] = {};   // each dry buffer's amplitude gain into each of the final mix's first six buffers
        const char* why = nullptr;   // null: the bus can replace the dry buffers; else why not
        int32_t why_mix = 0;
        int32_t why_type = -1;       // the effect type in the way, if that is why
    };
    const Route& route_for(int32_t mix_id, MixContext& mixes, EffectContext& effects);
    void skip(const Route& r);
    void leave(size_t resource);   // the voice channel left the bus without a ramp: its last bus samples go to the depop

    int32_t session_;
    uint32_t bus_index_, samples_;
    float* bus_;
    uint32_t layout_ = 0, out_layout_ = 0, logged_layout_ = 0;
    uint64_t frame_ = 0;
    std::vector<Chan> chans_;
    std::vector<Route> routes_;
    std::vector<ar::VoiceState> bus_state_;   // per voice channel resource (ramp_state)
    float depop_[kBusChannels] = {};          // last samples of voices gone from the bus, faded out on it (out)
    Route bad_;                               // route_for's answer for a mix id out of range
    std::vector<float> scratch_;   // the device channels with the bus added (out)
    float limit_gain_ = 1.0f;      // the sum limiter's gain (out)
    std::vector<bool> route_logged_;

    // the 10 s line
    int64_t next_log_ms_ = 0;
    uint64_t frames_ = 0, panned_ = 0, stale_ = 0, old_ = 0, not_playing_ = 0, dropped_out_ = 0;
    uint32_t panned_max_ = 0, panned_now_ = 0;
    uint64_t panned_kind_[3] = {};   // voice channels panned, by sound kind (Report::kind)
    float peak_ = 0.0f, limit_min_ = 1.0f;
    struct Skip {
        const char* why = nullptr;
        int32_t mix = 0, type = -1;
        uint64_t n = 0;
    };
    std::array<Skip, 4> skips_{};
    uint64_t skips_other_ = 0;

    // What the final mix's aux does (aux_probe), per buffer over the 10 s: the send's and the return's energy, and the energy of the
    // return minus the send delayed by 0..kAuxLags-1 frames (the game processes the ring later), so the best delay shows a pass-through
    // (about 0), a gain or EQ (some), or something else (about as much as the return).
    static constexpr uint32_t kAuxLags = 9;
    struct AuxStat {
        std::vector<float> history;   // the last kAuxLags frames of send, newest first
        double send = 0, ret = 0, diff[kAuxLags] = {};
        uint64_t frames = 0;
        uint64_t last_frame = ~0ull;   // a second aux on the same buffer in one frame isn't measured
    };
    std::array<AuxStat, kDry> aux_{};
    int64_t next_aux_log_ms_ = 0;
    void log_aux();

    // With positional_aux_bypass the panned voices skip the final mix's aux, which hands the mix back some whole frames later: the bus
    // waits as many frames, once aux_probe has measured the delay (a return equal to the send that many frames back, within -30 dB).
    void delay_bus(uint32_t layout, uint32_t samples);
    std::vector<float> delay_ring_;   // kAuxLags frames of each bus channel
    uint32_t delay_ = 0, delay_target_ = 0, delay_write_ = 0, delay_layout_ = 0;
    uint64_t delay_checked_ = 0;      // aux probe frames when the delay was last decided
    uint64_t probe_frame_ = 0;        // frame_ of the last aux_probe call
    int32_t delay_seen_ = -1;         // the delay the last check found (a new one is taken when two checks in a row agree)

    // the bus's level on the ear-level and the top speakers (the 10 s line), before the limiter
    double ear_energy_ = 0, top_energy_ = 0;
    uint64_t level_samples_ = 0;

    // [audio] positional_test = orbit (session 0 only): 1 kHz pulses (0.3 s on, 0.2 s off, -20 dBFS) added to the bus, panned like a
    // voice: 8 directions at ear level, the same 8 at 45 degrees up (2 pulses each), overhead, then a 12 s circle at 30 degrees up; again.
    void test_tone(uint32_t layout, uint32_t samples);
    uint64_t test_pos_ = 0;   // samples into the tour
    int32_t test_step_ = -1;  // the step last logged
    float test_g_[kBusChannels] = {};
    double test_phase_ = 0;

    // elevation of the panned voices (the 10 s line)
    uint64_t high_ = 0;       // panned voice channel frames more than 20 degrees up
    float max_el_ = -90.0f;   // the highest elevation seen (degrees, before positional_height)
};

}  // namespace nxrt::audio_native::positional
