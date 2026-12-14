// SPDX-License-Identifier: GPL-3.0-or-later
// Our own command list: what one audio frame asks the DSP to do, as plain records. Our generator (generator.h) builds them and our DSP
// (bridge.h) runs them on a frame's mix buffers (FrameBuffers); port_bridge.h converts the port's command lists into the same records
// (tests). Field meanings follow the console's DSP commands; the order and contents of a frame's list match what the Ryujinx.Audio port's
// CommandGenerator builds (Ryujinx, MIT; CommandType's values are its), checked in tests/test_audio_native_session.cpp.
//
// Voice, filter, depop and effect-result memory has the console's layout (audren_types.h: VoiceState, BiquadFilterState,
// EffectResultState); the records point at the session's copies.
#pragma once
#include <cstdint>
#include <cstring>
#include <variant>
#include <vector>

#include "../audren/audren_types.h"
#include "protocol.h"
#include "voice_source.h"

namespace nxrt::audren {
class IHardwareDevice;
class ICommand;
}

namespace nxrt::audio_native {

namespace ar = ::nxrt::audren;

// The console's DSP command types (the values Ryujinx.Audio's CommandType uses), for logs and per-type counts.
enum class CommandType : uint8_t {
    Invalid,
    PcmInt16DataSourceVersion1,
    PcmInt16DataSourceVersion2,
    PcmFloatDataSourceVersion1,
    PcmFloatDataSourceVersion2,
    AdpcmDataSourceVersion1,
    AdpcmDataSourceVersion2,
    Volume,
    VolumeRamp,
    BiquadFilter,
    BiquadFilterFloatCoeff,
    Mix,
    MixRamp,
    MixRampGrouped,
    DepopPrepare,
    DepopForMixBuffers,
    Delay,
    Upsample,
    DownMixSurroundToStereo,
    AuxiliaryBuffer,
    DeviceSink,
    CircularBufferSink,
    Reverb,
    Reverb3d,
    Performance,
    ClearMixBuffer,
    CopyMixBuffer,
    LimiterVersion1,
    LimiterVersion2,
    MultiTapBiquadFilter,
    MultiTapBiquadFilterFloatCoeff,
    CaptureBuffer,
    Compressor,
    BiquadFilterAndMix,
    BiquadFilterAndMixFloatCoeff,
    MultiTapBiquadFilterAndMix,
    MultiTapBiquadFilterAndMixFloatCoef,
    AuxiliaryBufferGrouped,
    FillMixBuffer,
    BiquadFilterCrossFade,
    MultiTapBiquadFilterCrossFade,
    FillBuffer,
};

// The DSP's clock (steady clock nanoseconds, or the tests' clock: dsp_switch.cpp).
uint64_t dsp_now_ns();
void set_dsp_clock_for_tests(uint64_t (*now)());  // null: the steady clock again

// [audio] positional = true (positional.h): what the device sink does with the frame's positional bus. It may replace `inputs` (the final
// mix channels the sink sends, `count` of them) with its own copies that have the bus added, or hand the bus to the device's spatial output.
struct PosSink {
    virtual void out(const float** inputs, uint32_t count, uint32_t samples, ar::IHardwareDevice& dev) = 0;
    // An aux effect on the final mix ran on `buffer` (0..5): what it sent and what came back this frame.
    virtual void aux_probe(uint32_t buffer, const float* send, const float* ret, uint32_t samples) = 0;

  protected:
    ~PosSink() = default;
};

// One frame's mix buffers and where it goes: BufferCount buffers of SampleCount floats (voice channels after the mixes').
struct FrameBuffers {
    ar::Span<float> Buffers;
    uint32_t SampleCount = 0;
    uint32_t SampleRate = 0;
    uint32_t BufferCount = 0;
    ar::IHardwareDevice* OutputDevice = nullptr;
    uint64_t StartTime = 0;  // dsp_now_ns() when the frame began (performance markers count from it)
    PosSink* Pos = nullptr;  // [audio] positional = true: the device sink hands it the frame (null: off)
    uint64_t GetTimeElapsedSinceDspStartedProcessing() const { return dsp_now_ns() - StartTime; }
};

// Field-wise equality for the port's wire structs the records carry (filters, aux addresses).
inline bool operator==(const ar::BiquadFilterParameter2& a, const ar::BiquadFilterParameter2& b) {
    return a.enable == b.enable && std::memcmp(a.numerator, b.numerator, sizeof(a.numerator)) == 0 &&
           std::memcmp(a.denominator, b.denominator, sizeof(a.denominator)) == 0;
}
inline bool operator==(const ar::AuxiliaryBufferAddresses& a, const ar::AuxiliaryBufferAddresses& b) {
    return a.send_buffer_info == b.send_buffer_info && a.send_buffer_info_base == b.send_buffer_info_base &&
           a.return_buffer_info == b.return_buffer_info && a.return_buffer_info_base == b.return_buffer_info_base;
}

struct ClearCmd {
    bool operator==(const ClearCmd&) const = default;
};
struct SourceCmd {
    SourceParams p;
    uint16_t out = 0;
    uint32_t count = 0;  // wave buffers in wb
    WaveBufferDesc wb[kWaveBuffers];
    ar::VoiceState* state = nullptr;
    bool operator==(const SourceCmd&) const = default;
};
struct VolumeCmd {
    int32_t in = 0, out = 0;
    float v0 = 0, v1 = 0;
    bool ramp = false;  // false: v1 only
    bool operator==(const VolumeCmd&) const = default;
};
struct MixCmd {
    int32_t in = 0, out = 0;
    float volume = 0;
    bool operator==(const MixCmd&) const = default;
};
struct MixRampCmd {
    int32_t in = 0, out = 0;
    float v0 = 0, v1 = 0;
    ar::VoiceState* state = nullptr;
    int32_t last = 0;  // last_samples slot
    bool operator==(const MixRampCmd&) const = default;
};
struct MixRampGroupedCmd {
    uint32_t count = 0;
    uint16_t in[24] = {}, out[24] = {};
    float v0[24] = {}, v1[24] = {};
    ar::VoiceState* state = nullptr;
    bool operator==(const MixRampGroupedCmd&) const = default;
};
struct DepopPrepareCmd {
    uint32_t count = 0;
    uint16_t out[24] = {};
    ar::VoiceState* state = nullptr;
    float* depop = nullptr;
    bool operator==(const DepopPrepareCmd&) const = default;
};
struct DepopForMixCmd {
    uint32_t offset = 0, count = 0;
    float decay = 0;
    float* depop = nullptr;
    bool operator==(const DepopForMixCmd&) const = default;
};
struct DownMixCmd {
    uint16_t in[6] = {}, out[6] = {};
    float coefs[4] = {};
    bool operator==(const DownMixCmd&) const = default;
};
struct BiquadCmd {
    int32_t in = 0, out = 0;
    uint32_t stages = 0;  // 1: one filter (tdf2); 2+: a multi-tap chain (df1 stages)
    ar::BiquadFilterParameter2 filter[4] = {};
    bool init[4] = {};  // clear that stage's state first
    ar::BiquadFilterState* state = nullptr;  // `stages` consecutive states
    bool operator==(const BiquadCmd&) const = default;
};
struct BiquadMixCmd {
    int32_t in = 0, out = 0;
    uint32_t taps = 1;  // 1 or 2
    ar::BiquadFilterParameter2 filter[2] = {};
    ar::BiquadFilterState* state[2] = {};
    ar::BiquadFilterState* prev[2] = {};
    bool init[2] = {};
    bool first = false;  // first mix buffer of this destination
    bool ramp = false;
    float v0 = 0, v1 = 0;
    ar::VoiceState* voice = nullptr;
    int32_t last = 0;
    bool operator==(const BiquadMixCmd&) const = default;
};
struct CopyCmd {
    int32_t in = 0, out = 0;
    bool operator==(const CopyCmd&) const = default;
};
struct FillCmd {
    float* dst = nullptr;
    int32_t length = 0;
    float value = 0;
    bool operator==(const FillCmd&) const = default;
};
enum class FxKind : uint8_t { Delay, Reverb, Reverb3d, LimiterV1, LimiterV2, Compressor };
struct EffectCmd {
    FxKind kind = FxKind::Delay;
    const void* key = nullptr;  // identity of the effect's state across frames
    bool enabled = false;
    bool long_pre_delay = false;  // reverb
    uint16_t channels = 0;
    uint16_t in[6] = {}, out[6] = {};
    ar::EffectResultState* result = nullptr;  // limiter v2 / compressor statistics, or null
    union {
        ar::DelayParameter delay;
        ar::ReverbParameter reverb;
        ar::Reverb3dParameter reverb3d;
        ar::LimiterParameter limiter;
        ar::CompressorParameter compressor;
    };
    EffectCmd() : delay{} {}
    bool operator==(const EffectCmd& o) const {
        if (kind != o.kind || key != o.key || enabled != o.enabled || long_pre_delay != o.long_pre_delay || channels != o.channels ||
            result != o.result || std::memcmp(in, o.in, sizeof(in)) != 0 || std::memcmp(out, o.out, sizeof(out)) != 0)
            return false;
        switch (kind) {
            case FxKind::Delay: return std::memcmp(&delay, &o.delay, sizeof(delay)) == 0;
            case FxKind::Reverb: return std::memcmp(&reverb, &o.reverb, sizeof(reverb)) == 0;
            case FxKind::Reverb3d: return std::memcmp(&reverb3d, &o.reverb3d, sizeof(reverb3d)) == 0;
            case FxKind::LimiterV1:
            case FxKind::LimiterV2: return std::memcmp(&limiter, &o.limiter, sizeof(limiter)) == 0;
            case FxKind::Compressor: return std::memcmp(&compressor, &o.compressor, sizeof(compressor)) == 0;
        }
        return false;
    }
};
struct AuxCmd {
    int32_t in = 0, out = 0;
    ar::AuxiliaryBufferAddresses info{};
    uint64_t ret_ring = 0, send_ring = 0;  // game rings: read (return) and written (send)
    uint32_t size = 0, update = 0, offset = 0;
    bool enabled = false;
    int8_t probe = -1;  // [audio] positional on: the final mix's buffer this aux channel reads (FrameBuffers::Pos measures it), else -1
    bool operator==(const AuxCmd&) const = default;
};
struct CaptureCmd {
    int32_t in = 0;
    uint64_t cpu_info = 0, dsp_info = 0, ring = 0;
    uint32_t size = 0, update = 0, offset = 0;
    bool enabled = false;
    bool operator==(const CaptureCmd&) const = default;
};
struct CircularSinkCmd {
    uint32_t count = 0;
    uint16_t in[6] = {};
    uint64_t buffer = 0, size = 0, offset = 0;
    bool operator==(const CircularSinkCmd&) const = default;
};
// Step 5 (upsample.h): the upsampler, the device sink and performance markers.
struct UpsampleCmd {
    // The session's upsampler: its output (48 kHz frames, one per channel slot), its inputs (source count and buffer indices, as the
    // sink set them) and each channel's history.
    float* out = nullptr;
    size_t out_len = 0;
    uint32_t out_samples = 0;
    uint32_t source_count = 0;
    const uint16_t* indices = nullptr;
    size_t indices_len = 0;
    UpsamplerChannelState* states = nullptr;
    size_t states_len = 0;
    uint32_t buffer_count = 0;          // the frame's mix buffer count (caps the channels upsampled)
    uint32_t in_samples = 0;            // the frame's sample count at the renderer's rate
    uint32_t count = 0;                 // inputs, and their buffer indices (copied for the list comparison)
    uint16_t in[6] = {};
    bool operator==(const UpsampleCmd&) const = default;
};
struct DeviceSinkCmd {
    const float* buffers = nullptr;  // the mix buffers, or the upsampler's output
    uint64_t buffers_len = 0;        // floats
    uint32_t count = 0;              // inputs
    uint16_t in[6] = {};
    bool operator==(const DeviceSinkCmd&) const = default;
};
struct PerfCmd {
    int32_t* base = nullptr;  // the performance entry in the game's buffer
    uint32_t start = 0, entries = 0, time = 0;  // byte offsets of its start time, entry count and processing time
    uint8_t kind = 0;  // 1: start, 2: end
    bool operator==(const PerfCmd&) const = default;
};
// Any other command of the port's (none is generated today): run as the port's own object.
struct PortCmd {
    ar::ICommand* cmd = nullptr;
    bool operator==(const PortCmd&) const { return true; }  // different objects on each side: compared by type and node only
};

using Cmd = std::variant<ClearCmd, SourceCmd, VolumeCmd, MixCmd, MixRampCmd, MixRampGroupedCmd, DepopPrepareCmd, DepopForMixCmd, DownMixCmd,
                         BiquadCmd, BiquadMixCmd, CopyCmd, FillCmd, EffectCmd, AuxCmd, CaptureCmd, CircularSinkCmd, UpsampleCmd,
                         DeviceSinkCmd, PerfCmd, PortCmd>;

struct Record {
    int32_t node = 0;
    bool enabled = true;  // false: skipped (the port's depop prepare for a voice that was not playing, and dropped voices)
    uint8_t port_type = 0;  // the port's CommandType, for logs and per-type counts
    uint32_t estimate = 0;  // the console DSP's estimated processing time (estimate.h), for voice dropping
    Cmd cmd;
};

}  // namespace nxrt::audio_native
