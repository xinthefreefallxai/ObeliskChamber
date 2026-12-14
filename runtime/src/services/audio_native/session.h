// SPDX-License-Identifier: GPL-3.0-or-later
// One audio renderer session of our own ([audio] renderer = native): what the Ryujinx.Audio port's AudioRenderSystem does for a session,
// on our own state (state.h), update reader (updater.h), command generator (generator.h) and DSP (bridge.h).
//
//   Initialize    checks the revision and the work buffer the game allocated (GetWorkBufferSize: the size the port asks for, which is
//                 what the game has been allocating; tests/test_audio_native_session.cpp compares the two over many configurations), and
//                 sizes the tables. The game's work buffer itself is not used: the tables are our own vectors.
//   Update        the game's RequestUpdate: our reader, the reply, the usage log line and the gauges.
//   generate()    a frame's records (the manager's audio thread, under the session lock), then render() runs them on our DSP and sends
//                 the device sink's samples to the device (outside the lock, as the port's DSP thread does). With voice dropping on (the
//                 game's configuration), voices are dropped from the records' estimated console DSP time (estimate.h) as the port does.
//   Start/Stop/Disable, the elapsed frame count, the rendering time limit, the voice drop parameter, QuerySystemEvent and
//   ExecuteAudioRendererRendering answer as the port does.
//
// Follows Ryujinx.Audio's AudioRenderSystem (Ryujinx, MIT). Our code.
#pragma once
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>
#include <vector>
#include "../audren/Integration/IHardwareDevice.h"
#include "../audren/Integration/IWritableEvent.h"
#include "bridge.h"
#include "dsp_switch.h"
#include "generator.h"
#include "positional.h"
#include "state.h"
#include "updater.h"
#include "audio_log.h"
#include "nxrt/log.h"

namespace nxrt::audio_native {

// Gauges of our sessions (audio.cpp adds them to the port's): voices in use, their queued wave buffers, memory pools, frames rendered.
inline std::atomic<int64_t> g_gauge_voices{0}, g_gauge_waves{0}, g_gauge_pools{0};
inline std::atomic<uint64_t> g_gauge_frames{0};

// ---- the work buffer the game allocates ----
// The size the port asks for (AudioRenderSystem.GetWorkBufferSize, Ryujinx MIT), written term by term from the port's object sizes, and
// whether the port's allocations would fit in a given size (its Initialize fails with WorkBufferTooSmall where one doesn't, or where one
// would be empty). We don't use the buffer, but the game sizes it from our answer and the answers must stay the port's.
namespace layout {
constexpr uint64_t kVoiceInfo = 0x218, kVoiceChannelResource = 0xD0, kVoiceState = 0xD8, kMixInfo = 0x940, kMemoryPoolInfo = 0x20;
constexpr uint64_t kSplitterState = 0x20, kSplitterDestinationV1 = 0xE0, kSplitterDestinationV2 = 0x128, kBiquadFilterState = 0x20;
constexpr uint64_t kAlign = 0x10;
inline uint64_t align_up(uint64_t v, uint64_t a) { return (v + a - 1) / a * a; }
inline uint64_t target(uint64_t size, uint64_t bytes, uint64_t align) { return align_up(size, align) + bytes; }
inline int32_t edge_matrix_size(int32_t n) { return ar::BitUtils::AlignUp(n * n, ar::Constants::BufferAlignment); }
inline int32_t node_states_size(int32_t n) { return n * n * 4 + 0xC * n + 2 * edge_matrix_size(n); }
inline uint64_t performance_size(const ar::AudioRendererConfiguration& c, const BehaviourInfo& b) {
    return PerformanceManager::BufferSize(c, b.GetPerformanceMetricsDataFormat());
}

inline uint64_t work_buffer_size(const ar::AudioRendererConfiguration& c) {
    BehaviourInfo b;
    b.SetUserRevision(c.revision);
    const uint64_t mixes = uint64_t{c.sub_mix_buffer_count} + 1;
    const uint64_t pools = uint64_t{c.effect_count} + uint64_t{c.voice_count} * ar::VoiceWaveBufferCount;
    uint64_t size = 0;
    size = target(size, 4 * uint64_t{c.sample_count} * (ar::VoiceChannelCountMax + uint64_t{c.mix_buffer_count}), 0x10);  // mix buffers
    size = target(size, 4 * uint64_t{ar::Constants::TargetSampleCount} * (ar::VoiceChannelCountMax + uint64_t{c.mix_buffer_count}) *
                            (uint64_t{c.sink_count} + c.sub_mix_buffer_count), 0x10);  // upsamplers
    size = target(size, 4 * align_up(c.mix_buffer_count, ar::Constants::BufferAlignment), ar::Constants::BufferAlignment);  // depop
    size = target(size, kVoiceInfo * c.voice_count, kAlign);
    size = target(size, 4 * uint64_t{c.voice_count}, 0x10);
    size = target(size, kVoiceChannelResource * c.voice_count, kAlign);
    size = target(size, kVoiceState * c.voice_count, kAlign);
    size = target(size, kMixInfo * mixes, kAlign);
    size = target(size, 4 * uint64_t{c.effect_count} * mixes, 0x10);
    size = target(size, 4 * mixes, 0x10);
    if (b.IsSplitterSupported()) {
        const int32_t n = static_cast<int32_t>(mixes);
        size += static_cast<uint64_t>(ar::BitUtils::AlignUp<int32_t>(node_states_size(n) + edge_matrix_size(n), 0x10));
    }
    size = target(size, kMemoryPoolInfo * pools, kAlign);
    if (b.IsSplitterSupported()) {
        size = target(size, kSplitterState * c.splitter_count, kAlign);
        const uint64_t dest = b.IsBiquadFilterParameterForSplitterEnabled() ? kSplitterDestinationV2 : kSplitterDestinationV1;
        size = target(size, dest * c.splitter_destination_count, kAlign);
        if (b.IsSplitterBugFixed()) size = target(size, 4 * uint64_t{c.splitter_destination_count}, 0x10);
    }
    if (b.IsBiquadFilterParameterForSplitterEnabled() && c.splitter_count > 0 && c.splitter_destination_count > 0)
        size = target(size, kBiquadFilterState * c.splitter_destination_count * 4, 0x10);
    size = target(size, kVoiceState * c.voice_count, kAlign);  // the DSP's voice states
    if (c.performance_metric_frames_count > 0) size += align_up(performance_size(c, b), ar::Constants::PerformanceMetricsPerFramesSizeAlignment);
    return align_up(size, ar::Constants::WorkBufferAlignment);
}

// The port's allocations in Initialize's order: false where one is empty or past `capacity`.
inline bool work_buffer_fits(const ar::AudioRendererConfiguration& c, uint64_t capacity) {
    BehaviourInfo b;
    b.SetUserRevision(c.revision);
    uint64_t offset = 0;
    auto alloc = [&](uint64_t bytes, uint64_t align) {
        if (bytes == 0) return false;
        const uint64_t at = align_up(offset, align);
        if (at + bytes > capacity) return false;
        offset = at + bytes;
        return true;
    };
    const uint64_t mixes = uint64_t{c.sub_mix_buffer_count} + 1;
    const uint64_t pools = uint64_t{c.effect_count} + uint64_t{c.voice_count} * ar::VoiceWaveBufferCount;
    if (!alloc(4 * uint64_t{c.sample_count} * (ar::VoiceChannelCountMax + uint64_t{c.mix_buffer_count}), 0x10)) return false;
    if (!alloc(4 * uint64_t{ar::Constants::TargetSampleCount} * (ar::VoiceChannelCountMax + uint64_t{c.mix_buffer_count}) *
                   (uint64_t{c.sink_count} + c.sub_mix_buffer_count), 0x10))
        return false;
    if (!alloc(4 * align_up(c.mix_buffer_count, ar::Constants::BufferAlignment), ar::Constants::BufferAlignment)) return false;
    if (b.IsBiquadFilterParameterForSplitterEnabled() && c.splitter_count > 0 && c.splitter_destination_count > 0)
        if (!alloc(kBiquadFilterState * c.splitter_destination_count * 4, 0x10)) return false;
    if (!alloc(kVoiceInfo * c.voice_count, kAlign)) return false;
    if (!alloc(4 * uint64_t{c.voice_count}, 0x10)) return false;
    if (!alloc(kVoiceChannelResource * c.voice_count, kAlign)) return false;
    if (!alloc(kVoiceState * c.voice_count, kAlign)) return false;
    if (!alloc(kMixInfo * mixes, kAlign)) return false;
    if (c.effect_count != 0) alloc(4 * uint64_t{c.effect_count} * mixes, 0x10);  // not checked by the port
    if (!alloc(4 * mixes, 0x10)) return false;
    if (b.IsSplitterSupported()) {
        const int32_t n = static_cast<int32_t>(mixes);
        const bool nodes = alloc(static_cast<uint64_t>(node_states_size(n)), 1);
        const bool edges = alloc(static_cast<uint64_t>(edge_matrix_size(n)), 1);
        if (!nodes || !edges) return false;
    }
    if (!alloc(kMemoryPoolInfo * pools, kAlign)) return false;
    if (b.IsSplitterSupported() && c.splitter_count > 0 && c.splitter_destination_count > 0) {
        if (!alloc(kSplitterState * c.splitter_count, kAlign)) return false;
        const uint64_t dest = b.IsBiquadFilterParameterForSplitterEnabled() ? kSplitterDestinationV2 : kSplitterDestinationV1;
        if (!alloc(dest * c.splitter_destination_count, kAlign)) return false;
    }
    if (!alloc(kVoiceState * c.voice_count, kAlign)) return false;
    if (c.performance_metric_frames_count > 0 && !alloc(performance_size(c, b), ar::Constants::BufferAlignment)) return false;
    return true;
}
}  // namespace layout

// The console's tick (19.2 MHz) from the steady clock, as the port's TickSource.
inline uint64_t system_ticks() {
    const uint64_t ns = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    return ns * 192 / 10000;
}

struct SessionTestAccess;  // tests only: generates a frame of an inactive session (as the port's tests call GenerateCommandList)

class Session {
    friend struct SessionTestAccess;

  public:
    Session(int32_t session_id, ar::IWritableEvent* event) : session_id_(session_id), event_(event) {}
    ~Session() {
        if (usage_.updates > 0) log_usage();
        g_gauge_voices.fetch_sub(gauge_voices_, std::memory_order_relaxed);
        g_gauge_waves.fetch_sub(gauge_waves_, std::memory_order_relaxed);
        g_gauge_pools.fetch_sub(gauge_pools_, std::memory_order_relaxed);
    }
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    static uint64_t GetWorkBufferSize(const ar::AudioRendererConfiguration& c) { return layout::work_buffer_size(c); }

    ar::ResultCode Initialize(const ar::AudioRendererConfiguration& c, uint64_t work_buffer_size, uint64_t applet_resource_id) {
        if (!BehaviourInfo::CheckValidRevision(c.revision)) return ar::ResultCode::OperationFailed;
        if (GetWorkBufferSize(c) > work_buffer_size || !layout::work_buffer_fits(c, work_buffer_size)) return ar::ResultCode::WorkBufferTooSmall;
        NXLOG_I("AudioRenderer", "Initializing with REV%d (our renderer)", BehaviourInfo::GetRevisionNumber(c.revision));
        behaviour_.SetUserRevision(c.revision);
        config_ = c;
        sample_rate_ = c.sample_rate;
        sample_count_ = c.sample_count;
        mix_buffer_count_ = c.mix_buffer_count;
        execution_mode_ = c.execution_mode;
        rendering_device_ = c.rendering_device;
        applet_resource_id_ = applet_resource_id;
        const uint32_t pool_count = c.effect_count + c.voice_count * ar::VoiceWaveBufferCount;
        pools_.assign(pool_count, MemoryPoolInfo{});
        gauge_set(g_gauge_pools, gauge_pools_, pool_count);
        mix_buffer_.assign(static_cast<size_t>(sample_count_) * (ar::VoiceChannelCountMax + mix_buffer_count_), 0.0f);
        pos_.reset();
        if (positional::mode() == positional::Mode::Pan) {
            // [audio] positional = true: the bus's buffers after the voice channels' (our renderer at 48 kHz only: the bus skips the upsampler)
            if (renderer_mode() != RendererMode::Native) {
                AN_LOG_I("audio", "positional: session %d not panned: [audio] renderer isn't native", session_id_);
            } else if (sample_rate_ != 48000 || sample_count_ != static_cast<uint32_t>(ar::Constants::TargetSampleCount)) {
                AN_LOG_I("audio", "positional: session %d not panned: it renders at %u Hz, %u samples a frame", session_id_, sample_rate_, sample_count_);
            } else {
                const uint32_t bus = mix_buffer_count_ + ar::VoiceChannelCountMax;
                mix_buffer_.assign(static_cast<size_t>(sample_count_) * (bus + positional::kBusChannels), 0.0f);
                pos_ = std::make_unique<positional::Mixer>(session_id_, c.voice_count, bus, mix_buffer_.data() + static_cast<size_t>(bus) * sample_count_,
                                                           sample_count_);
            }
        }
        depop_.assign(layout::align_up(c.mix_buffer_count, ar::Constants::BufferAlignment), 0.0f);
        upsamplers_ = std::make_unique<UpsamplerManager>(c.sink_count + c.sub_mix_buffer_count);
        voices_.Initialize(c.voice_count);
        mixes_.Initialize(c.sub_mix_buffer_count + 1, c.effect_count, behaviour_);
        splitters_.Initialize(behaviour_, c.splitter_count, c.splitter_destination_count);
        effects_.Initialize(c.effect_count, behaviour_.IsEffectInfoVersion2Supported() ? c.effect_count : 0);
        sinks_.Initialize(c.sink_count);
        perf_ = c.performance_metric_frames_count > 0 ? PerformanceManager::Create(c, behaviour_.GetPerformanceMetricsDataFormat()) : nullptr;
        rendering_time_limit_ = 100;
        voice_drop_enabled_ = c.voice_drop_enabled && execution_mode_ == ar::server::AudioRendererExecutionMode::Auto;
        voice_drop_count_ = 0;
        voice_drop_parameter_ = 1.0f;
        estimator_ = Estimator(Estimator::version_for(behaviour_), sample_count_, mix_buffer_count_);
        elapsed_frames_ = 0;
        return ar::ResultCode::Success;
    }

    void Start() {
        NXLOG_I("AudioRenderer", "Starting renderer id %d", session_id_);
        std::lock_guard<std::mutex> hold(lock_);
        elapsed_frames_ = 0;
        active_ = true;
    }
    void Stop() {
        NXLOG_I("AudioRenderer", "Stopping renderer id %d", session_id_);
        std::lock_guard<std::mutex> hold(lock_);
        active_ = false;
    }
    void Disable() {
        std::lock_guard<std::mutex> hold(lock_);
        active_ = false;
    }

    // The game's update: reads `in`, writes the reply to `out` and the performance history to `perf_out`.
    ar::ResultCode Update(Span<uint8_t> out, Span<uint8_t> perf_out, Span<const uint8_t> in) {
        std::lock_guard<std::mutex> hold(lock_);
        const uint64_t start = system_ticks();
        out.Clear();
        UpdateRefs refs{behaviour_, Span<MemoryPoolInfo>(pools_.data(), pools_.size()), voices_, mixes_, effects_, sinks_, splitters_, perf_.get(),
                        mix_buffer_count_, active_, elapsed_frames_};
        const ar::ResultCode r = update(refs, in, out, perf_out, &retired_);
        if (r != ar::ResultCode::Success) return r;
        if (event_ != nullptr) event_->Clear();
        if (positional::mode() == positional::Mode::Log) positional::log_status(voices_, pos3d_next_ms_);
        track_usage();
        update_ticks_ += system_ticks() - start;
        return r;
    }

    // The frame's records, when the session is active (the manager's audio thread, then render()). Returns false when inactive: then,
    // as the port, nothing else happens (no frame, no performance entry, no elapsed frame), except that the effects, sinks and
    // upsamplers updates retired are freed (the previous frame, the last that could use them, has been rendered).
    bool generate(ar::IHardwareDevice* device) {
        std::lock_guard<std::mutex> hold(lock_);
        if (!active_) {
            release_retired();
            return false;
        }
        generate_locked(device);
        return true;
    }
    // Runs the generated frame on our DSP; the device sink sends to `device`. guest_shadow: writes to the game's memory (aux and capture
    // rings, circular sinks) go to private copies, for [audio] renderer = shadow (dsp().guest_copies_match() then compares them).
    void render(ar::IHardwareDevice* device, bool guest_shadow = false) {
        frame_buffers_.OutputDevice = device;
        frame_buffers_.StartTime = dsp_now_ns();
        run_dsp_frame(dsp_, frame_buffers_, frame_.records, guest_shadow);
        (void)dsp_now_ns();  // the frame's end (the port reads its clock here too; keeps test clocks in step)
    }
    // generate() and render(), then the session's event (the game waits on it for the next update).
    void frame(ar::IHardwareDevice* device) {
        if (!generate(device)) return;
        render(device);
        if (event_ != nullptr) event_->Signal();
    }

    uint32_t GetSampleRate() const { return sample_rate_; }
    uint32_t GetSampleCount() const { return sample_count_; }
    uint32_t GetMixBufferCount() const { return mix_buffer_count_; }
    bool IsActive() const { return active_; }
    int32_t GetSessionId() const { return session_id_; }
    uint64_t elapsed_frames() const { return elapsed_frames_; }
    void SetRenderingTimeLimitPercent(uint32_t percent) { rendering_time_limit_ = percent; }  // as the port: stored as given (it asserts <= 100 in debug)
    uint32_t GetRenderingTimeLimit() const { return rendering_time_limit_; }
    void SetVoiceDropParameter(float p) { voice_drop_parameter_ = std::clamp(p, 0.0f, 4.0f); }
    float GetVoiceDropParameter() const { return voice_drop_parameter_; }
    ar::ResultCode QuerySystemEvent(ar::IWritableEvent*& e) const {
        e = nullptr;
        if (execution_mode_ == ar::server::AudioRendererExecutionMode::Manual) return ar::ResultCode::UnsupportedOperation;
        e = event_;
        return ar::ResultCode::Success;
    }
    ar::ResultCode ExecuteAudioRendererRendering() const {
        if (execution_mode_ == ar::server::AudioRendererExecutionMode::Manual && rendering_device_ == ar::server::AudioRendererRenderingDevice::Cpu)
            return ar::ResultCode::InvalidExecutionContextOperation;  // the console aborts here
        return ar::ResultCode::UnsupportedOperation;
    }
    NativeDsp& dsp() { return dsp_; }
    const FrameBuffers& frame_buffers() const { return frame_buffers_; }

  private:
    // The effects and sinks updates replaced, and the upsamplers released, once no frame can use them.
    void release_retired() {
        retired_.clear();  // the previous frame has been rendered
        upsamplers_->collect();
    }

    // The port's GetMaxAllocatedTimeForDsp: the session's share of the console DSP's frame time, in the estimates' units.
    int32_t max_dsp_time() const {
        return static_cast<int32_t>(static_cast<float>(ar::Constants::AudioProcessorMaxUpdateTimePerSessions) * behaviour_.GetAudioRendererProcessingTimeLimit() *
                                    (static_cast<float>(rendering_time_limit_) / 100.0f));
    }

    // The port's ComputeVoiceDrop on our records: from the first data source or performance record, voice by voice in the frame's
    // order (highest priority first), while the voices' estimate is over the time left for them, each voice's records are disabled
    // (its depop prepares enabled instead) and the voice is flagged, until a voice of the highest priority. As the port, the outer
    // loop's i++ skips the record the inner loop stopped on. Returns the number of voices dropped.
    uint32_t compute_voice_drop(std::vector<Record>& records, uint32_t voices_estimated, int64_t delta_time_dsp) {
        using T = CommandType;
        const size_t count = records.size();
        size_t i = 0;
        for (; i < count; i++) {
            const T t = static_cast<T>(records[i].port_type);
            if (t == T::AdpcmDataSourceVersion1 || t == T::AdpcmDataSourceVersion2 || t == T::PcmInt16DataSourceVersion1 ||
                t == T::PcmInt16DataSourceVersion2 || t == T::PcmFloatDataSourceVersion1 || t == T::PcmFloatDataSourceVersion2 || t == T::Performance)
                break;
        }
        uint32_t dropped = 0;
        for (; i < count; i++) {
            const int32_t target = records[i].node;
            if (static_cast<int64_t>(voices_estimated) <= delta_time_dsp || static_cast<ar::NodeIdType>(target >> 28) != ar::NodeIdType::Voice) break;
            VoiceInfo& voice = voices_.GetState((target >> 16) & 0xFFF);
            if (voice.Priority == static_cast<uint32_t>(ar::Constants::VoiceHighestPriority)) break;
            dropped++;
            voice.VoiceDropFlag = true;
            // The port logs every dropped voice; at 200 frames a second that can flood the log, so only the first 32 and then every 1000th.
            {
                static std::atomic<uint32_t> logged{0};
                const uint32_t n = logged.fetch_add(1, std::memory_order_relaxed);
                if (n < 32 || n % 1000 == 0) AN_LOG_W("AudioRenderer", "Dropping voice %d (drop %u)", voice.NodeId, n + 1);
            }
            for (; i < count; i++) {
                Record& r = records[i];
                if (r.node != target) break;
                const T t = static_cast<T>(r.port_type);
                if (t == T::DepopPrepare) {
                    r.enabled = true;
                } else if (t == T::Performance || !r.enabled) {
                    continue;
                } else {
                    r.enabled = false;
                    voices_estimated -= static_cast<uint32_t>(voice_drop_parameter_ * static_cast<float>(r.estimate));
                }
            }
        }
        return dropped;
    }

    void generate_locked(ar::IHardwareDevice* device) {
        release_retired();
        for (MemoryPoolInfo& p : pools_) p.IsUsed = false;
        const uint64_t start = system_ticks();
        if (perf_) {
            perf_->TapFrame(false, voice_drop_count_, rendering_start_tick_);  // our thread never runs behind its own DSP
            voice_drop_count_ = 0;
            rendering_start_tick_ = 0;
        }
        frame_buffers_ = FrameBuffers{};
        frame_buffers_.Buffers = Span<float>(mix_buffer_.data(), mix_buffer_.size());
        frame_buffers_.SampleCount = sample_count_, frame_buffers_.SampleRate = sample_rate_;
        frame_buffers_.BufferCount = mix_buffer_count_ + ar::VoiceChannelCountMax;
        if (pos_) {  // [audio] positional = true: the bus's buffers, the layout the output takes this frame
            frame_buffers_.BufferCount += positional::kBusChannels;
            uint32_t layout = device != nullptr ? device->GetPositionalChannelCount() : 0;
            if (layout == 0 && device != nullptr) layout = device->GetChannelCount();
            pos_->begin_frame(layout);
            frame_buffers_.Pos = pos_.get();
        }
        RendererContext ctx;
        ctx.ChannelCount = device != nullptr ? device->GetChannelCount() : 2;
        ctx.Behaviour = &behaviour_;
        ctx.DepopBuffer = Span<float>(depop_.data(), depop_.size());
        ctx.MixBufferCount = mix_buffer_count_;
        ctx.SessionId = session_id_;
        ctx.Upsamplers = upsamplers_.get();
        frame_.clear();
        voices_.Sort();
        Generator g(frame_, sample_count_, ctx, voices_, mixes_, effects_, sinks_, splitters_, perf_.get(), &estimator_, pos_.get());
        g.voices();
        const uint32_t voices_estimated = static_cast<uint32_t>(voice_drop_parameter_ * static_cast<float>(g.estimated()));
        g.sub_mixes();
        g.final_mixes();
        g.sinks(frame_buffers_);
        if (pos_) pos_->end_frame();
        const uint32_t total_estimated = static_cast<uint32_t>(voice_drop_parameter_ * static_cast<float>(g.estimated()));
        if (voice_drop_enabled_) {
            const int64_t max_dsp = max_dsp_time();
            const int64_t rest = static_cast<int64_t>(static_cast<uint32_t>(total_estimated - voices_estimated));  // a uint difference (wraps)
            const int64_t delta = std::max<int64_t>(max_dsp - rest, 0);
            voice_drop_count_ = compute_voice_drop(frame_.records, voices_estimated, delta);
        }
        voices_.UpdateForCommandGeneration();
        if (behaviour_.IsEffectInfoVersion2Supported()) effects_.UpdateResultStateForCommandGeneration();
        generate_ticks_ = system_ticks() - start;
        rendering_start_tick_ = system_ticks();
        elapsed_frames_++;
        int64_t voices = 0, waves = 0;
        for (uint32_t i = 0; i < voices_.GetCount(); i++) {
            const VoiceInfo& v = voices_.GetState(static_cast<int32_t>(i));
            if (v.InUse) voices++, waves += static_cast<int64_t>(v.WaveBuffersCount);
        }
        gauge_set(g_gauge_voices, gauge_voices_, voices);
        gauge_set(g_gauge_waves, gauge_waves_, waves);
        g_gauge_frames.fetch_add(1, std::memory_order_relaxed);
    }

    static void gauge_set(std::atomic<int64_t>& total, int64_t& mine, int64_t now) {
        total.fetch_add(now - mine, std::memory_order_relaxed);
        mine = now;
    }
    // What the game asks of the renderer: the most voices playing at once, their formats, rates and channel counts, the effect types.
    // One `audren-use` line per 2000 updates and one when the session ends (the port's line, same fields).
    struct Usage {
        uint64_t updates = 0;
        uint32_t max_voices = 0, max_effects = 0;
        uint64_t formats[8] = {};
        uint64_t rates[9] = {};
        uint32_t channel_mask = 0, effect_mask = 0;
        uint64_t drop_flags = 0;
    } usage_;
    void track_usage() {
        usage_.updates++;
        uint32_t active = 0;
        static const uint32_t kRates[8] = {8000, 11025, 16000, 22050, 24000, 32000, 44100, 48000};
        for (uint32_t i = 0; i < voices_.GetCount(); i++) {
            const VoiceInfo& v = voices_.GetState(static_cast<int32_t>(i));
            if (!v.InUse || v.PlayState != ar::server::PlayState::Started || v.WaveBuffersCount == 0) continue;
            active++;
            const uint32_t f = static_cast<uint32_t>(v.SampleFormat);
            if (f < 8) usage_.formats[f]++;
            size_t r = 8;
            for (size_t k = 0; k < 8; k++)
                if (v.SampleRate == kRates[k]) r = k;
            usage_.rates[r]++;
            if (v.ChannelsCount < 32) usage_.channel_mask |= 1u << v.ChannelsCount;
            if (v.VoiceDropFlag) usage_.drop_flags++;
        }
        uint32_t fx = 0;
        for (uint32_t i = 0; i < effects_.GetCount(); i++) {
            const BaseEffect& e = *effects_.GetEffect(static_cast<int32_t>(i));
            if (e.IsEnabled) fx++, usage_.effect_mask |= 1u << static_cast<uint32_t>(e.Type);
        }
        usage_.max_voices = std::max(usage_.max_voices, active);
        usage_.max_effects = std::max(usage_.max_effects, fx);
        if (usage_.updates % 2000 == 0) log_usage();
    }
    void log_usage() const {
        static const char* kNames[9] = {"8k", "11.025k", "16k", "22.05k", "24k", "32k", "44.1k", "48k", "other"};
        char rates[160];
        int n = 0;
        rates[0] = 0;
        for (size_t k = 0; k < 9 && n < 140; k++)
            if (usage_.rates[k]) n += std::snprintf(rates + n, sizeof rates - static_cast<size_t>(n), " %s=%llu", kNames[k], static_cast<unsigned long long>(usage_.rates[k]));
        auto u = [](uint64_t v) { return static_cast<unsigned long long>(v); };
        AN_LOG_I("audren-use",  // under the session lock, which the audio thread takes: never wait on the game log here

                "updates %llu: max playing voices %u (of %u), voice-updates by format pcm8=%llu pcm16=%llu pcm24/32=%llu float=%llu adpcm=%llu, by rate:%s, channel counts mask 0x%x, "
                "max enabled effects %u, effect type mask 0x%x (1 BufferMix 2 Aux 3 Delay 4 Reverb 5 Reverb3d 6 Biquad 7 Limiter 8 Capture 9 Compressor), dropped voices %llu",
                u(usage_.updates), usage_.max_voices, voices_.GetCount(), u(usage_.formats[1]), u(usage_.formats[2]), u(usage_.formats[3] + usage_.formats[4]),
                u(usage_.formats[5]), u(usage_.formats[6]), rates, usage_.channel_mask, usage_.max_effects, usage_.effect_mask >> 1, u(usage_.drop_flags));
    }

    std::mutex lock_;
    int32_t session_id_;
    ar::IWritableEvent* event_;
    ar::AudioRendererConfiguration config_{};
    ar::server::AudioRendererExecutionMode execution_mode_ = ar::server::AudioRendererExecutionMode::Auto;
    ar::server::AudioRendererRenderingDevice rendering_device_ = ar::server::AudioRendererRenderingDevice::Dsp;
    uint64_t applet_resource_id_ = 0;
    bool active_ = false;
    BehaviourInfo behaviour_;
    std::vector<MemoryPoolInfo> pools_;
    std::unique_ptr<UpsamplerManager> upsamplers_;  // before the sinks and retired_: a device sink gives its upsampler back when destroyed
    VoiceContext voices_;
    MixContext mixes_;
    SinkContext sinks_;
    SplitterContext splitters_;
    EffectContext effects_;
    std::unique_ptr<PerformanceManager> perf_;
    Retired retired_;
    uint32_t sample_rate_ = 0, sample_count_ = 0, mix_buffer_count_ = 0;
    std::vector<float> mix_buffer_, depop_;
    uint32_t rendering_time_limit_ = 100;
    bool voice_drop_enabled_ = false;
    uint32_t voice_drop_count_ = 0;  // voices dropped in the last frame (the next frame's performance header reports it)
    float voice_drop_parameter_ = 1.0f;
    Estimator estimator_;
    uint64_t elapsed_frames_ = 0;
    uint64_t rendering_start_tick_ = 0, update_ticks_ = 0, generate_ticks_ = 0;
    std::unique_ptr<positional::Mixer> pos_;   // [audio] positional = true: our panning of 3D voices (positional.h)
    int64_t pos3d_next_ms_ = 0;   // [audio] positional: when this session logs its next debug line (positional.h)
    Frame frame_;
    FrameBuffers frame_buffers_;
    NativeDsp dsp_;
    int64_t gauge_voices_ = 0, gauge_waves_ = 0, gauge_pools_ = 0;
};

}  // namespace nxrt::audio_native
