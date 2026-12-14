// SPDX-License-Identifier: GPL-3.0-or-later
// Our own command generator. It walks our session's state (state.h) and builds one frame's records (cmd.h) directly, in the order the
// Ryujinx.Audio port's CommandGenerator builds its command list, with the same contents and the same state changes (previous volumes,
// filter restarts, splitter flags, effect status, sink offsets, memory pool use), performance markers, the upsampler and the device sink
// included (upsample.h runs those). Each record gets the console DSP's estimated processing time (estimate.h) and the generator keeps
// their total, as the port's CommandBuffer does; the session (session.h) drops voices from it when the game asks for voice dropping.
//
// The walk order and every rule here follow Ryujinx.Audio's CommandGenerator and CommandBuffer (Ryujinx, MIT). Checked against the port
// frame by frame in tests/test_audio_native_session.cpp and, in play, by [audio] renderer = shadow.
#pragma once
#include <cstring>
#include <memory>
#include <vector>

#include "bridge.h"
#include "cmd.h"
#include "estimate.h"
#include "positional.h"
#include "state.h"

namespace nxrt::audio_native {

// A performance marker: the start or the end of a timed node.
enum class PerfMark : uint8_t { Start, End };

// One frame built by our generator.
struct Frame {
    std::vector<Record> records;
    void clear() { records.clear(); }
};

inline SourceFormat to_format(ar::SampleFormat f) { return static_cast<SourceFormat>(static_cast<uint8_t>(f)); }


// The port's DataSourceVersion2Command type for a sample format.
inline CommandType v2_type(ar::SampleFormat f) {
    switch (f) {
        case ar::SampleFormat::PcmInt16: return CommandType::PcmInt16DataSourceVersion2;
        case ar::SampleFormat::PcmFloat: return CommandType::PcmFloatDataSourceVersion2;
        case ar::SampleFormat::Adpcm: return CommandType::AdpcmDataSourceVersion2;
        default: NXAUDREN_FATAL("NotImplementedException: unsupported sample format for DataSourceVersion2Command");  // as the port
    }
}

class Generator {
  public:
    // `estimator`: each record's estimated processing time (none: 0). `pos`: [audio] positional = true, our panning of 3D voices
    // (positional.h; null: off, the port's frame exactly).
    Generator(Frame& out, uint32_t sample_count, RendererContext& ctx, VoiceContext& voices, MixContext& mixes,
              EffectContext& effects, SinkContext& sinks, SplitterContext& splitters, PerformanceManager* perf, const Estimator* estimator = nullptr,
              positional::Mixer* pos = nullptr)
        : out_(out), n_(sample_count), ctx_(ctx), voices_(voices), mixes_(mixes), effects_(effects), sinks_(sinks), splitters_(splitters),
          perf_(perf), estimator_(estimator), pos_(pos) {
        emit(ar::Constants::InvalidNodeId, CommandType::ClearMixBuffer, ClearCmd{});
    }

    void voices() {
        for (uint32_t i = 0; i < voices_.GetCount(); i++) {
            VoiceInfo& v = voices_.GetSortedState(static_cast<int32_t>(i));
            if (!v.ShouldSkip() && v.UpdateForCommandGeneration(voices_)) {
                const int32_t node = v.NodeId;
                PerfEntryAddresses pe;
                const bool timed = perf_ && perf_->GetNextEntry(pe, ar::PerformanceEntryType::Voice, node);
                if (timed) performance(pe, PerfMark::Start, node);
                voice(v);
                if (timed) performance(pe, PerfMark::End, node);
            }
        }
        splitters_.UpdateInternalState();
    }

    void sub_mixes() {
        for (uint32_t id = 0; id < mixes_.GetCount(); id++) {
            MixInfo& m = mixes_.GetSortedState(static_cast<int32_t>(id));
            if (m.IsUsed && m.MixId != ar::Constants::FinalMixId) {
                PerfEntryAddresses pe;
                const bool timed = perf_ && perf_->GetNextEntry(pe, ar::PerformanceEntryType::SubMix, m.NodeId);
                if (timed) performance(pe, PerfMark::Start, m.NodeId);
                sub_mix(m);
                if (timed) performance(pe, PerfMark::End, m.NodeId);
            }
        }
    }

    void final_mixes() {
        const int32_t node = mixes_.GetFinalState().NodeId;
        PerfEntryAddresses pe;
        const bool timed = perf_ && perf_->GetNextEntry(pe, ar::PerformanceEntryType::FinalMix, node);
        if (timed) performance(pe, PerfMark::Start, node);
        final_mix();
        if (timed) performance(pe, PerfMark::End, node);
    }

    // The total of the records' estimates so far (the port's CommandBuffer.EstimatedProcessingTime: a uint that wraps).
    uint32_t estimated() const { return estimated_; }

    void sinks(const FrameBuffers& list) {
        MixInfo& fm = mixes_.GetFinalState();
        for (uint32_t i = 0; i < sinks_.GetCount(); i++) {
            BaseSink& s = sinks_.GetSink(static_cast<int32_t>(i));
            if (s.IsUsed) sink(s, fm, list);
        }
    }

  private:
    template <class C>
    Record& emit(int32_t node, CommandType type, const C& c, bool enabled = true) {
        Record& r = out_.records.emplace_back();
        r.node = node;
        r.port_type = static_cast<uint8_t>(type);
        r.enabled = enabled;
        r.cmd = c;
        if (estimator_ != nullptr) {
            r.estimate = (*estimator_)(r);
            estimated_ += r.estimate;
        }
        return r;
    }
    void performance(PerfEntryAddresses& pe, PerfMark type, int32_t node) {
        PerfCmd c;
        c.base = pe.BaseMemory;
        c.start = pe.StartTimeOffset, c.entries = pe.EntryCountOffset, c.time = pe.ProcessingTimeOffset;
        c.kind = type == PerfMark::Start ? 1 : type == PerfMark::End ? 2 : 0;
        emit(node, CommandType::Performance, c);
    }
    bool timed_detail(PerfEntryAddresses& pe, ar::PerformanceDetailType d, ar::PerformanceEntryType e, int32_t node) {
        return perf_ && perf_->IsTargetNodeId(node) && perf_->GetNextEntry(pe, d, e, node);
    }

    void depop_prepare(ar::VoiceState* state, uint32_t count, uint32_t offset, int32_t node, bool was_playing) {
        DepopPrepareCmd c;
        c.count = std::min<uint32_t>(count, 24);
        for (uint32_t k = 0; k < 24; k++) c.out[k] = static_cast<uint16_t>(offset + k);
        c.state = state;
        c.depop = ctx_.DepopBuffer.Data;
        emit(node, CommandType::DepopPrepare, c, was_playing);
    }

    void data_source(VoiceInfo& v, ar::Span<ar::VoiceState> dsp, int32_t channel) {
        if (v.MixId != ar::Constants::UnusedMixId) {
            MixInfo& mix = mixes_.GetState(v.MixId);
            depop_prepare(dsp.Data, mix.BufferCount, mix.BufferOffset, v.NodeId, v.WasPlaying);
        } else if (v.SplitterId != ar::Constants::UnusedSplitterId) {
            int32_t dest_id = 0;
            while (true) {
                SplitterDestination d = splitters_.GetDestination(static_cast<int32_t>(v.SplitterId), dest_id++);
                if (d.IsNull()) break;
                if (d.IsConfigured()) {
                    const int32_t mix_id = d.DestinationId();
                    if (static_cast<int64_t>(mix_id) < static_cast<int64_t>(mixes_.GetCount()) && mix_id != ar::Constants::UnusedSplitterIdInt) {
                        MixInfo& mix = mixes_.GetState(mix_id);
                        depop_prepare(dsp.Data, mix.BufferCount, mix.BufferOffset, v.NodeId, v.WasPlaying);
                        d.MarkAsNeedToUpdateInternalState();
                    }
                }
            }
        }
        if (v.WasPlaying) return;
        const uint16_t base = static_cast<uint16_t>(ctx_.MixBufferCount);
        SourceCmd s;
        s.p.rate = v.SampleRate, s.p.pitch = v.Pitch, s.p.behaviour = static_cast<uint16_t>(v.DecodingBehaviour);
        s.state = dsp.Data;
        s.count = kWaveBuffers;
        CommandType type;
        const bool v2 = ctx_.Behaviour->IsWaveBufferVersion2Supported();
        for (uint32_t i = 0; i < kWaveBuffers; i++) s.wb[i] = to_desc(v.WaveBuffers[i].ToCommon(v2 ? 2 : 1));
        if (v2) {
            s.p.format = to_format(v.SampleFormat);
            s.p.quality = static_cast<SrcQuality>(v.SrcQuality);
            s.p.channel = channel, s.p.channels = static_cast<int32_t>(v.ChannelsCount);
            s.out = static_cast<uint16_t>(channel + base);
            if (v.SampleFormat == ar::SampleFormat::Adpcm) {
                s.p.coefs = reinterpret_cast<const int16_t*>(static_cast<uintptr_t>(v.DataSourceStateAddressInfo.GetReference(true)));
                s.p.ncoefs = static_cast<size_t>(v.DataSourceStateAddressInfo.Size / 2);
            }
            type = v2_type(v.SampleFormat);
        } else if (v.SampleFormat == ar::SampleFormat::Adpcm) {
            s.p.format = SourceFormat::Adpcm;
            s.out = base;
            s.p.coefs = reinterpret_cast<const int16_t*>(static_cast<uintptr_t>(v.DataSourceStateAddressInfo.GetReference(true)));
            s.p.ncoefs = static_cast<size_t>(v.DataSourceStateAddressInfo.Size / 2);
            type = CommandType::AdpcmDataSourceVersion1;
        } else {
            if (v.SampleFormat != ar::SampleFormat::PcmInt16 && v.SampleFormat != ar::SampleFormat::PcmFloat)
                NXAUDREN_FATAL("NotImplementedException: unsupported data source");  // as the port
            s.p.format = v.SampleFormat == ar::SampleFormat::PcmInt16 ? SourceFormat::Pcm16 : SourceFormat::Float;
            s.p.channel = channel, s.p.channels = static_cast<int32_t>(v.ChannelsCount);
            s.out = static_cast<uint16_t>(channel + base);
            type = v.SampleFormat == ar::SampleFormat::PcmInt16 ? CommandType::PcmInt16DataSourceVersion1 : CommandType::PcmFloatDataSourceVersion1;
        }
        emit(v.NodeId, type, s);
    }

    void voice_filters(VoiceInfo& v, ar::Span<ar::VoiceState> state, int32_t base, int32_t offset, int32_t node) {
        auto filters = ar::Span<ar::BiquadFilterParameter2>(v.BiquadFilters.data(), v.BiquadFilters.size());
        ar::Span<bool> need_init = v.BiquadFilterNeedInitialization();
        ar::Span<ar::BiquadFilterState> st = ar::Span<ar::BiquadFilterState>(state.Data->biquad_filter_state, ar::VoiceBiquadFilterCount);
        if (ctx_.Behaviour->UseMultiTapBiquadFilterProcessing() && filters[0].enable && filters[1].enable) {
            BiquadCmd c;
            c.in = c.out = base + offset;
            c.stages = static_cast<uint32_t>(filters.Length);
            for (uint32_t k = 0; k < c.stages && k < 4; k++) c.filter[k] = filters[k], c.init[k] = !need_init[k];
            c.state = st.Data;
            emit(node, CommandType::MultiTapBiquadFilter, c);
            return;
        }
        for (size_t i = 0; i < filters.Length; i++) {
            if (!filters[i].enable) continue;
            BiquadCmd c;
            c.in = c.out = base + offset;
            c.stages = 1;
            c.filter[0] = filters[i];
            c.init[0] = !need_init[i];
            c.state = st.Data + i;
            emit(node, CommandType::BiquadFilter, c);
        }
    }

    // A filtered mix through a splitter destination's filters (one or both). voice: the voice's state for the ramp's last sample, or
    // null for a mix's send (no ramp).
    void filtered_mix(SplitterDestination& d, float v0, float v1, uint32_t in, uint32_t out, int32_t last, ar::VoiceState* voice, bool ramp,
                      bool& first, int32_t node) {
        ar::BiquadFilterParameter2& f0 = d.GetBiquadFilterParameter(0);
        ar::BiquadFilterParameter2& f1 = d.GetBiquadFilterParameter(1);
        ar::Span<ar::BiquadFilterState> st = splitters_.GetBiquadFilterState(d);
        BiquadMixCmd c;
        c.in = static_cast<uint16_t>(in), c.out = static_cast<uint16_t>(out);
        c.v0 = v0, c.v1 = v1, c.last = last, c.voice = voice, c.ramp = ramp, c.first = first;
        if (f0.enable && f1.enable) {
            c.taps = 2;
            c.filter[0] = f0, c.filter[1] = f1;
            c.state[0] = st.Data + 0, c.state[1] = st.Data + 1, c.prev[0] = st.Data + 2, c.prev[1] = st.Data + 3;
            c.init[0] = c.init[1] = !d.IsBiquadFilterEnabledPrev();
            emit(node, CommandType::MultiTapBiquadFilterAndMix, c);
            d.UpdateBiquadFilterEnabledPrev(0);
            d.UpdateBiquadFilterEnabledPrev(1);
        } else if (f0.enable || f1.enable) {
            c.taps = 1;
            c.filter[0] = f0.enable ? f0 : f1;
            c.state[0] = st.Data + 0, c.prev[0] = st.Data + 1;
            c.init[0] = !d.IsBiquadFilterEnabledPrev();
            emit(node, CommandType::BiquadFilterAndMix, c);
            d.UpdateBiquadFilterEnabledPrev(f0.enable ? 0 : 1);
        }
        first = false;
    }

    void voice_mix_splitter(SplitterDestination d, ar::Span<ar::VoiceState> state, uint32_t offset, uint32_t count, uint32_t index, int32_t node) {
        ar::Span<float> vol = d.MixBufferVolume();
        ar::Span<float> prev = d.PreviousMixBufferVolume();
        bool first = true;
        for (uint32_t i = 0; i < count; i++) {
            const float p = prev[i], m = vol[i];
            if (m != 0.0f || p != 0.0f) {
                filtered_mix(d, p, m, index, offset + i, static_cast<int32_t>(i), state.Data, true, first, node);
            }
        }
    }

    void voice_mix(ar::Span<const float> vol, ar::Span<const float> prev, ar::Span<ar::VoiceState> state, uint32_t offset, uint32_t count, uint32_t index,
                   int32_t node) {
        if (count > static_cast<uint32_t>(ar::Constants::VoiceChannelCountMax)) {
            MixRampGroupedCmd g;
            g.count = std::min<uint32_t>(count, 24);
            for (uint32_t i = 0; i < g.count; i++) {
                g.in[i] = static_cast<uint16_t>(index);
                g.out[i] = static_cast<uint16_t>(offset + i);
                g.v0[i] = prev[i];
                g.v1[i] = vol[i];
            }
            g.state = state.Data;
            emit(node, CommandType::MixRampGrouped, g);
            return;
        }
        for (uint32_t i = 0; i < count; i++) {
            const float p = prev[i], m = vol[i];
            if (m != 0.0f || p != 0.0f)
                emit(node, CommandType::MixRamp,
                     MixRampCmd{static_cast<uint16_t>(index), static_cast<uint16_t>(offset + i), p, m, state.Data, static_cast<int32_t>(i)});
        }
    }

    void voice(VoiceInfo& v) {
        const int32_t node = v.NodeId;
        const uint32_t channels = v.ChannelsCount;
        auto resource_ids = ar::Span<int32_t>(v.ChannelResourceIds.data(), v.ChannelResourceIds.size());
        auto filters = ar::Span<ar::BiquadFilterParameter2>(v.BiquadFilters.data(), v.BiquadFilters.size());
        for (int32_t ch = 0; ch < static_cast<int32_t>(channels); ch++) {
            ar::Span<ar::VoiceState> dsp = voices_.GetUpdateStateForDsp(resource_ids[ch]);
            VoiceChannelResource& res = voices_.GetChannelResource(resource_ids[ch]);
            ar::PerformanceDetailType detail = ar::PerformanceDetailType::Adpcm;
            if (v.SampleFormat == ar::SampleFormat::PcmInt16) detail = ar::PerformanceDetailType::PcmInt16;
            else if (v.SampleFormat == ar::SampleFormat::PcmFloat) detail = ar::PerformanceDetailType::PcmFloat;

            PerfEntryAddresses pe;
            bool timed = timed_detail(pe, detail, ar::PerformanceEntryType::Voice, node);
            if (timed) performance(pe, PerfMark::Start, node);
            data_source(v, dsp, ch);
            if (timed) performance(pe, PerfMark::End, node);

            if (v.WasPlaying) {
                v.PreviousVolume = 0.0f;
                continue;
            }
            if (!v.HasAnyDestination()) continue;

            const uint32_t index = ctx_.MixBufferCount + static_cast<uint32_t>(ch);
            timed = timed_detail(pe, ar::PerformanceDetailType::BiquadFilter, ar::PerformanceEntryType::Voice, node);
            if (timed) performance(pe, PerfMark::Start, node);
            voice_filters(v, dsp, static_cast<int32_t>(ctx_.MixBufferCount), ch, node);
            if (timed) performance(pe, PerfMark::End, node);

            timed = timed_detail(pe, ar::PerformanceDetailType::VolumeRamp, ar::PerformanceEntryType::Voice, node);
            if (timed) performance(pe, PerfMark::Start, node);
            emit(node, CommandType::VolumeRamp, VolumeCmd{static_cast<uint16_t>(index), static_cast<uint16_t>(index), v.PreviousVolume, v.Volume, true});
            if (timed) performance(pe, PerfMark::End, node);
            v.PreviousVolume = v.Volume;

            if (v.MixId == ar::Constants::UnusedMixId) {
                if (v.SplitterId != ar::Constants::UnusedSplitterId) {
                    int32_t dest_id = ch;
                    while (true) {
                        SplitterDestination d = splitters_.GetDestination(static_cast<int32_t>(v.SplitterId), dest_id);
                        if (d.IsNull()) break;
                        dest_id += static_cast<int32_t>(channels);
                        if (!d.IsConfigured()) continue;
                        const int32_t mix_id = d.DestinationId();
                        if (static_cast<int64_t>(mix_id) < static_cast<int64_t>(mixes_.GetCount()) && mix_id != ar::Constants::UnusedSplitterIdInt) {
                            MixInfo& mix = mixes_.GetState(mix_id);
                            if (d.IsBiquadFilterEnabled())
                                voice_mix_splitter(d, dsp, mix.BufferOffset, mix.BufferCount, index, node);
                            else
                                voice_mix(d.MixBufferVolume(), d.PreviousMixBufferVolume(), dsp, mix.BufferOffset, mix.BufferCount, index, node);
                            d.MarkAsNeedToUpdateInternalState();
                        }
                    }
                }
            } else {
                MixInfo& mix = mixes_.GetState(v.MixId);
                timed = timed_detail(pe, ar::PerformanceDetailType::Mix, ar::PerformanceEntryType::Voice, node);
                if (timed) performance(pe, PerfMark::Start, node);
                if (pos_ != nullptr)
                    positional_mix(v, resource_ids[ch], res, mix, dsp, index, node);
                else
                    voice_mix(ar::Span<const float>(res.Mix.data(), res.Mix.size()), ar::Span<const float>(res.PreviousMix.data(), res.PreviousMix.size()), dsp,
                              mix.BufferOffset, mix.BufferCount, index, node);
                if (timed) performance(pe, PerfMark::End, node);
                res.UpdateState();
            }

            ar::Span<bool> need_init = v.BiquadFilterNeedInitialization();
            for (size_t i = 0; i < need_init.Length; i++) need_init[i] = filters[i].enable;
        }
    }

    // [audio] positional = true: the voice channel's mix, with the bus in place of the destination mix's first six buffers when the
    // Mixer pans it (or did last frame: the game's ramp to those buffers then starts from 0, the bus ramps out).
    void positional_mix(const VoiceInfo& v, int32_t resource, const VoiceChannelResource& res, MixInfo& mix, ar::Span<ar::VoiceState> dsp,
                        uint32_t index, int32_t node) {
        positional::Plan p;
        pos_->plan(v, resource, res, mixes_, effects_, p);
        std::array<float, ar::MixBufferCountMax> vol = res.Mix, prev = res.PreviousMix;
        const uint32_t dry = std::min<uint32_t>(p.dry, static_cast<uint32_t>(vol.size()));
        for (uint32_t i = 0; i < dry; i++) {
            if (p.zero_now) vol[i] = 0.0f;
            if (p.zero_before) prev[i] = 0.0f;
        }
        voice_mix(ar::Span<const float>(vol.data(), vol.size()), ar::Span<const float>(prev.data(), prev.size()), dsp, mix.BufferOffset,
                  mix.BufferCount, index, node);
        for (uint32_t k = 0; k < p.channels; k++) {
            if (p.v0[k] == 0.0f && p.v1[k] == 0.0f) continue;
            Record& r = emit(node, CommandType::MixRamp, MixRampCmd{static_cast<int32_t>(index), static_cast<int32_t>(p.bus + k), p.v0[k], p.v1[k],
                                                                    pos_->ramp_state(resource), static_cast<int32_t>(k)});
            estimated_ -= r.estimate;   // not counted toward the game's DSP time (voice dropping sees the frame it would without the bus)
            r.estimate = 0;
        }
    }

    // ---- effects ----
    template <class P>
    static void effect_io(EffectCmd& e, const P& p, uint32_t offset) {
        e.channels = p.channel_count;
        for (size_t i = 0; i < p.channel_count && i < 6; i++) {
            e.in[i] = static_cast<uint16_t>(offset + p.input[i]);
            e.out[i] = static_cast<uint16_t>(offset + p.output[i]);
        }
    }
    static bool valid_channels(uint16_t c) { return c == 1 || c == 2 || c == 4 || c == 6; }
    // 5.1 effects: the console's legacy channel order (FL FR BL BR FC LFE) to the channel resources' (FL FR FC LFE BL BR), or back.
    static void remap(uint16_t* b, bool to_resource) {
        const uint16_t x2 = b[2], x3 = b[3], x4 = b[4], x5 = b[5];
        if (to_resource) b[2] = x4, b[3] = x5, b[4] = x2, b[5] = x3;
        else b[2] = x4, b[3] = x5, b[4] = x2, b[5] = x3;
    }
    static void remap_to_resource(bool supported, EffectCmd& e) {
        if (!supported && e.channels == 6) remap(e.in, true), remap(e.out, true);
    }
    static void remap_to_legacy(bool supported, EffectCmd& e) {
        if (supported && e.channels == 6) remap(e.in, false), remap(e.out, false);
    }

    void effect(MixInfo& mix, int32_t effect_id, BaseEffect& fx) {
        const int32_t node = mix.NodeId;
        const bool is_final = mix.MixId == ar::Constants::FinalMixId;
        PerfEntryAddresses pe;
        const bool timed = perf_ && perf_->GetNextEntry(pe, fx.GetPerformanceDetailType(),
                                                         is_final ? ar::PerformanceEntryType::FinalMix : ar::PerformanceEntryType::SubMix, node);
        if (timed) performance(pe, PerfMark::Start, node);
        const uint32_t off = mix.BufferOffset;
        const bool new_mapping = ctx_.Behaviour->IsNewEffectChannelMappingSupported();
        switch (fx.Type) {
            case ar::EffectType::BufferMix: {
                auto& e = static_cast<BufferMixEffectInfo&>(fx);
                if (e.IsEnabled)
                    for (uint32_t i = 0; i < e.Parameter.mixes_count; i++)
                        if (e.Parameter.volumes[i] != 0.0f)
                            emit(node, CommandType::Mix,
                                 MixCmd{static_cast<uint16_t>(off + e.Parameter.input[i]), static_cast<uint16_t>(off + e.Parameter.output[i]),
                                        e.Parameter.volumes[i]});
                break;
            }
            case ar::EffectType::AuxiliaryBuffer: {
                auto& e = static_cast<AuxiliaryBufferEffectInfo&>(fx);
                if (e.IsEnabled) {
                    e.GetWorkBuffer(0);
                    e.GetWorkBuffer(1);
                }
                if (e.State.send_buffer_info_base != 0 && e.State.return_buffer_info_base != 0) {
                    uint32_t write = 0;
                    int32_t i = 0;
                    for (uint32_t left = e.Parameter.channel_count; left != 0; left--, i++) {
                        const uint32_t next = write + n_;
                        AuxCmd a;
                        a.in = static_cast<int32_t>(off + e.Parameter.input[i]), a.out = static_cast<int32_t>(off + e.Parameter.output[i]);
                        a.info = e.State;
                        a.send_ring = e.State.send_buffer_info_base, a.ret_ring = e.State.return_buffer_info_base;
                        a.size = e.Parameter.buffer_storage_size, a.update = left != 1 ? 0 : next, a.offset = write, a.enabled = e.IsEnabled;
                        if (pos_ != nullptr && is_final && e.Parameter.input[i] < positional::kDry) a.probe = static_cast<int8_t>(e.Parameter.input[i]);
                        emit(node, CommandType::AuxiliaryBuffer, a);
                        write = next;
                    }
                }
                break;
            }
            case ar::EffectType::Delay: {
                auto& e = static_cast<DelayEffectInfo&>(fx);
                (void)e.GetSingleBuffer();
                if (valid_channels(e.Parameter.channel_count)) {
                    EffectCmd c;
                    c.kind = FxKind::Delay, c.key = e.key(), c.enabled = e.IsEnabled, c.delay = e.Parameter;
                    effect_io(c, e.Parameter, off);
                    remap_to_resource(new_mapping, c);
                    emit(node, CommandType::Delay, c);
                }
                break;
            }
            case ar::EffectType::Reverb: {
                auto& e = static_cast<ReverbEffectInfo&>(fx);
                (void)e.GetSingleBuffer();
                if (valid_channels(e.Parameter.channel_count)) {
                    EffectCmd c;
                    c.kind = FxKind::Reverb, c.key = e.key(), c.enabled = e.IsEnabled, c.reverb = e.Parameter;
                    c.long_pre_delay = mix.IsLongSizePreDelaySupported;
                    effect_io(c, e.Parameter, off);
                    remap_to_legacy(new_mapping, c);
                    emit(node, CommandType::Reverb, c);
                }
                break;
            }
            case ar::EffectType::Reverb3d: {
                auto& e = static_cast<Reverb3dEffectInfo&>(fx);
                (void)e.GetSingleBuffer();
                if (valid_channels(e.Parameter.channel_count)) {
                    EffectCmd c;
                    c.kind = FxKind::Reverb3d, c.key = e.key(), c.enabled = e.IsEnabled, c.reverb3d = e.Parameter;
                    effect_io(c, e.Parameter, off);
                    remap_to_legacy(new_mapping, c);
                    emit(node, CommandType::Reverb3d, c);
                }
                break;
            }
            case ar::EffectType::BiquadFilter: {
                auto& e = static_cast<BiquadFilterEffectInfo&>(fx);
                if (e.IsEnabled) {
                    const bool init = e.Parameter.status == ar::UsageState::Invalid ||
                                      (e.Parameter.status == ar::UsageState::New && !ctx_.Behaviour->IsBiquadFilterEffectStateClearBugFixed());
                    ar::BiquadFilterParameter2 f{};
                    f.enable = true;
                    std::memcpy(f.denominator, e.Parameter.denominator, sizeof(f.denominator));
                    std::memcpy(f.numerator, e.Parameter.numerator, sizeof(f.numerator));
                    for (int32_t i = 0; i < static_cast<int32_t>(e.Parameter.channel_count); i++) {
                        BiquadCmd c;
                        c.in = static_cast<int32_t>(off) + e.Parameter.input[i], c.out = static_cast<int32_t>(off) + e.Parameter.output[i];
                        c.stages = 1, c.filter[0] = f, c.init[0] = init, c.state = e.State.data() + i;
                        emit(node, CommandType::BiquadFilter, c);
                    }
                } else {
                    for (int32_t i = 0; i < static_cast<int32_t>(e.Parameter.channel_count); i++) {
                        const uint32_t in = off + e.Parameter.input[i], o = off + e.Parameter.output[i];
                        if (in != o) emit(node, CommandType::CopyMixBuffer, CopyCmd{static_cast<uint16_t>(in), static_cast<uint16_t>(o)});
                    }
                }
                break;
            }
            case ar::EffectType::Limiter: {
                auto& e = static_cast<LimiterEffectInfo&>(fx);
                (void)e.GetSingleBuffer();
                if (valid_channels(e.Parameter.channel_count)) {
                    EffectCmd c;
                    const bool v2 = ctx_.Behaviour->IsEffectInfoVersion2Supported();
                    c.kind = v2 ? FxKind::LimiterV2 : FxKind::LimiterV1, c.key = e.key(), c.enabled = e.IsEnabled, c.limiter = e.Parameter;
                    if (v2 && e.Parameter.statistics_enabled) c.result = &effects_.GetDspState(effect_id);
                    effect_io(c, e.Parameter, off);
                    emit(node, v2 ? CommandType::LimiterVersion2 : CommandType::LimiterVersion1, c);
                }
                break;
            }
            case ar::EffectType::CaptureBuffer: {
                auto& e = static_cast<CaptureBufferEffectInfo&>(fx);
                if (e.IsEnabled) e.GetWorkBuffer(0);
                if (e.State.send_buffer_info_base != 0) {
                    uint32_t write = 0;
                    int32_t i = 0;
                    for (uint32_t left = e.Parameter.channel_count; left != 0; left--, i++) {
                        const uint32_t next = write + n_;
                        if (e.State.send_buffer_info != 0) {
                            CaptureCmd a;
                            a.in = static_cast<int32_t>(off + e.Parameter.input[i]);
                            a.cpu_info = e.State.send_buffer_info;
                            a.dsp_info = e.State.send_buffer_info + kAuxHeaderSize;
                            a.ring = e.State.send_buffer_info_base;
                            a.size = e.Parameter.buffer_storage_size, a.update = left != 1 ? 0 : next, a.offset = write, a.enabled = e.IsEnabled;
                            emit(node, CommandType::CaptureBuffer, a);
                        }
                        write = next;
                    }
                }
                break;
            }
            case ar::EffectType::Compressor: {
                auto& e = static_cast<CompressorEffectInfo&>(fx);
                if (valid_channels(e.Parameter.channel_count)) {
                    EffectCmd c;
                    c.kind = FxKind::Compressor, c.key = e.key(), c.enabled = e.IsEnabled, c.compressor = e.Parameter;
                    if (e.Parameter.statistics_enabled) c.result = &effects_.GetDspState(effect_id);
                    effect_io(c, e.Parameter, off);
                    emit(node, CommandType::Compressor, c);
                }
                break;
            }
            default:
                NXAUDREN_FATAL("NotImplementedException: unsupported effect type");  // as the port
        }
        if (timed) performance(pe, PerfMark::End, node);
        fx.UpdateForCommandGeneration();
    }

    void effects(MixInfo& mix) {
        ar::Span<int32_t> order = mix.EffectProcessingOrderArray();
        for (int32_t i = 0; i < static_cast<int32_t>(effects_.GetCount()); i++) {
            const int32_t id = order[static_cast<size_t>(i)];
            if (id == ar::Constants::InvalidProcessingOrder) break;
            BaseEffect& fx = *effects_.GetEffect(id);
            if (!fx.ShouldSkip()) effect(mix, id, fx);
        }
    }

    // ---- mixes ----
    void mix_sends(MixInfo& mix) {
        if (!mix.HasAnyDestination()) return;
        if (mix.DestinationMixId != ar::Constants::UnusedMixId) {
            MixInfo& dst = mixes_.GetState(mix.DestinationMixId);
            for (uint32_t b = 0; b < mix.BufferCount; b++)
                for (uint32_t db = 0; db < dst.BufferCount; db++) {
                    const float vol = mix.Volume * mix.GetMixBufferVolume(static_cast<int32_t>(b), static_cast<int32_t>(db));
                    if (vol != 0.0f)
                        emit(mix.NodeId, CommandType::Mix,
                             MixCmd{static_cast<uint16_t>(mix.BufferOffset + b), static_cast<uint16_t>(dst.BufferOffset + db), vol});
                }
            return;
        }
        if (mix.DestinationSplitterId == ar::Constants::UnusedSplitterId) return;
        int32_t dest_id = 0;
        while (true) {
            const int32_t dest_index = dest_id++;
            SplitterDestination d = splitters_.GetDestination(static_cast<int32_t>(mix.DestinationSplitterId), dest_index);
            if (d.IsNull()) break;
            if (!d.IsConfigured()) continue;
            const int32_t mix_id = d.DestinationId();
            if (static_cast<int64_t>(mix_id) >= static_cast<int64_t>(mixes_.GetCount()) || mix_id == ar::Constants::UnusedSplitterIdInt) continue;
            MixInfo& dst = mixes_.GetState(mix_id);
            const uint32_t in = mix.BufferOffset + (static_cast<uint32_t>(dest_index) % mix.BufferCount);
            bool first = true;
            for (uint32_t db = 0; db < dst.BufferCount; db++) {
                const float vol = mix.Volume * d.GetMixVolume(static_cast<int32_t>(db));
                if (vol == 0.0f) continue;
                if (d.IsBiquadFilterEnabled())
                    filtered_mix(d, 0.0f, vol, in, dst.BufferOffset + db, 0, nullptr, false, first, mix.NodeId);
                else
                    emit(mix.NodeId, CommandType::Mix, MixCmd{static_cast<uint16_t>(in), static_cast<uint16_t>(dst.BufferOffset + db), vol});
            }
        }
    }

    void depop_for_mix(MixInfo& m) {
        emit(m.NodeId, CommandType::DepopForMixBuffers,
             DepopForMixCmd{m.BufferOffset, m.BufferCount, m.SampleRate == 48000 ? 0.962189f : 0.943695f, ctx_.DepopBuffer.Data});
    }

    void sub_mix(MixInfo& m) {
        depop_for_mix(m);
        effects(m);
        PerfEntryAddresses pe;
        const bool timed = timed_detail(pe, ar::PerformanceDetailType::Mix, ar::PerformanceEntryType::SubMix, m.NodeId);
        if (timed) performance(pe, PerfMark::Start, m.NodeId);
        mix_sends(m);
        if (timed) performance(pe, PerfMark::End, m.NodeId);
    }

    void final_mix() {
        MixInfo& m = mixes_.GetFinalState();
        depop_for_mix(m);
        effects(m);
        const int32_t node = m.NodeId;
        PerfEntryAddresses pe;
        const bool timed = timed_detail(pe, ar::PerformanceDetailType::Mix, ar::PerformanceEntryType::FinalMix, node);
        if (timed) performance(pe, PerfMark::Start, node);
        if (m.Volume != 1.0f) {
            for (uint32_t b = 0; b < m.BufferCount; b++) {
                const bool sub = timed_detail(pe, ar::PerformanceDetailType::VolumeRamp, ar::PerformanceEntryType::FinalMix, node);
                if (sub) performance(pe, PerfMark::Start, node);
                const uint16_t idx = static_cast<uint16_t>(m.BufferOffset + b);
                emit(node, CommandType::Volume, VolumeCmd{idx, idx, 0.0f, m.Volume, false});
                if (sub) performance(pe, PerfMark::End, node);
            }
        }
        if (timed) performance(pe, PerfMark::End, node);
    }

    // ---- sinks ----
    void sink(BaseSink& s, MixInfo& fm, const FrameBuffers& list) {
        PerfEntryAddresses pe;
        const bool timed = perf_ && perf_->GetNextEntry(pe, ar::PerformanceEntryType::Sink, s.NodeId);
        if (timed) performance(pe, PerfMark::Start, s.NodeId);
        if (!s.ShouldSkip) {
            const int32_t node = ar::Constants::InvalidNodeId;
            if (s.Type == ar::SinkType::CircularBuffer) {
                auto& c = static_cast<CircularBufferSink&>(s);
                CircularSinkCmd k;
                k.count = std::min<uint32_t>(c.Parameter.input_count, 6);
                for (uint32_t i = 0; i < k.count; i++) k.in[i] = static_cast<uint16_t>(fm.BufferOffset + c.Parameter.input[i]);
                k.buffer = c.CircularBufferAddressInfo.GetReference(true);
                k.size = c.Parameter.buffer_size;
                k.offset = c.CurrentWriteOffset;
                emit(node, CommandType::CircularBufferSink, k);
            } else if (s.Type == ar::SinkType::Device) {
                auto& d = static_cast<DeviceSink&>(s);
                if (list.SampleRate != 48000 && d.UpsamplerInfo == nullptr) d.UpsamplerInfo = ctx_.Upsamplers->Allocate();
                const bool custom = ctx_.ChannelCount == 2 && d.Parameter.down_mix_parameter_enabled;
                if (custom || (ctx_.ChannelCount == 2 && d.Parameter.input_count == 6)) {
                    DownMixCmd m;
                    for (int k = 0; k < 6; k++) m.in[k] = m.out[k] = static_cast<uint16_t>(fm.BufferOffset + d.Parameter.input[k]);
                    for (int k = 0; k < 4; k++) m.coefs[k] = custom ? d.DownMixCoefficients[k] : ar::Constants::DefaultSurroundToStereoCoefficients[k];
                    emit(node, CommandType::DownMixSurroundToStereo, m);
                }
                const uint32_t inputs = std::min<uint32_t>(d.Parameter.input_count, 6);
                if (d.UpsamplerInfo != nullptr) {
                    // The upsampler learns its inputs here, as the port's command does when it is built.
                    Upsampler& info = *d.UpsamplerInfo;
                    info.SourceSampleCount = d.Parameter.input_count;
                    info.InputBufferIndices.assign(d.Parameter.input_count, uint16_t{0});
                    for (uint32_t i = 0; i < inputs; i++)  // a count past 6 (bad input) reads past the port's input array; ours leaves 0
                        info.InputBufferIndices[i] = static_cast<uint16_t>(fm.BufferOffset + d.Parameter.input[i]);
                    if (info.BufferStates.size() != d.Parameter.input_count) info.BufferStates.assign(d.Parameter.input_count, UpsamplerChannelState{});
                    UpsampleCmd u;
                    u.out = info.OutputBuffer, u.out_len = info.OutputLength, u.out_samples = info.SampleCount;
                    u.source_count = info.SourceSampleCount;
                    u.indices = info.InputBufferIndices.data(), u.indices_len = info.InputBufferIndices.size();
                    u.states = info.BufferStates.data(), u.states_len = info.BufferStates.size();
                    u.buffer_count = list.BufferCount, u.in_samples = list.SampleCount;
                    u.count = inputs;
                    for (uint32_t i = 0; i < inputs; i++) u.in[i] = info.InputBufferIndices[i];
                    emit(node, CommandType::Upsample, u);
                }
                DeviceSinkCmd k;
                if (d.UpsamplerInfo != nullptr) k.buffers = d.UpsamplerInfo->OutputBuffer, k.buffers_len = d.UpsamplerInfo->OutputLength;
                else k.buffers = list.Buffers.Data, k.buffers_len = list.Buffers.Length;
                k.count = inputs;
                for (uint32_t i = 0; i < inputs; i++) k.in[i] = static_cast<uint16_t>(fm.BufferOffset + d.Parameter.input[i]);
                emit(node, CommandType::DeviceSink, k);
            } else {
                NXAUDREN_FATAL("NotImplementedException: unsupported sink type");  // as the port
            }
            s.UpdateForCommandGeneration();
        }
        if (timed) performance(pe, PerfMark::End, s.NodeId);
    }

    Frame& out_;
    uint32_t n_;
    RendererContext& ctx_;
    VoiceContext& voices_;
    MixContext& mixes_;
    EffectContext& effects_;
    SinkContext& sinks_;
    SplitterContext& splitters_;
    PerformanceManager* perf_;
    const Estimator* estimator_;
    positional::Mixer* pos_;
    uint32_t estimated_ = 0;
};

}  // namespace nxrt::audio_native
