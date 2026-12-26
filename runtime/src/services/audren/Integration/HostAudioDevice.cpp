// SPDX-License-Identifier: GPL-3.0-or-later
// Implementation of HostAudioDevice / HostAudioDeviceDriver (see HostAudioDevice.h).
#include "HostAudioDevice.h"

#include <chrono>
#include <mutex>
#include <vector>

#include "../Dsp/PcmHelper.h"
#include "nxrt/audio_sink.h"
#include "nxrt/config.h"
#include "nxrt/log.h"

namespace nxrt::audren {

namespace {

// The sink this device last opened, with the parameters it was opened with. All HostAudioDevice instances share the host sink, so the
// open state is process wide. Guarded by gSinkMutex.
std::mutex gSinkMutex;
std::shared_ptr<::nxrt::audio::AudioSink> gOpenSink;
uint32_t gOpenRate = 0;
uint32_t gOpenChannels = 0;
// After a failed open: the next try of that same sink waits a second (no output device yet, or it was unplugged: each try enumerates
// the endpoints, too much for every 5 ms frame); another sink (set_sink) is tried at once. The frames in between are dropped;
// GetQueuedNanoseconds then reports no clock, so the renderer paces itself by the host clock. Also guarded by gSinkMutex.
std::chrono::steady_clock::time_point gNextOpenTry{};
const ::nxrt::audio::AudioSink* gFailedSink = nullptr;   // compared only, never dereferenced
bool gOpenFailLogged = false;

}  // namespace

HostAudioDevice::HostAudioDevice(uint32_t sampleRate, uint32_t channelCount) : _sampleRate(sampleRate), _channelCount(channelCount) {
    NXAUDREN_ASSERT(channelCount == 2 || channelCount == 6);
}

void HostAudioDevice::SetVolume(float volume) { _volume = volume; }

float HostAudioDevice::GetVolume() { return _volume; }

uint32_t HostAudioDevice::GetSampleRate() { return _sampleRate; }

uint32_t HostAudioDevice::GetChannelCount() { return _channelCount; }

void HostAudioDevice::AppendBuffer(Span<const int16_t> data, uint32_t channelCount) {
    NXAUDREN_ASSERT(channelCount > 0);

    std::vector<float> positional;  // [audio] positional: the bus AppendPositional left for these frames (used once, whatever happens)
    positional.swap(_positional);

    const size_t frames = data.Length / channelCount;

    if (frames == 0) {
        return;
    }

    // Interleaved, scaled, at this device's channel count.
    std::vector<int16_t> out(frames * _channelCount, 0);

    const uint32_t copyChannels = channelCount < _channelCount ? channelCount : _channelCount;

    for (size_t frame = 0; frame < frames; frame++) {
        for (uint32_t c = 0; c < copyChannels; c++) {
            const int16_t sample = data[frame * channelCount + c];

            // C# PcmHelper.Saturate(sample * volume) for the scaled case; the unit volume is a copy.
            out[frame * _channelCount + c] = _volume == 1.0f ? sample : PcmHelper::Saturate(static_cast<float>(sample) * _volume);
        }
    }

    std::lock_guard<std::mutex> guard(gSinkMutex);

    std::shared_ptr<::nxrt::audio::AudioSink> sink = ::nxrt::audio::sink();

    if (sink != gOpenSink || _sampleRate != gOpenRate || _channelCount != gOpenChannels) {
        // A new sink object was installed with set_sink (it closes the previous one), or the stream format changed: (re)open.
        if (gOpenSink != nullptr && sink == gOpenSink) {
            gOpenSink->close();
        }

        const auto now = std::chrono::steady_clock::now();
        if (gOpenSink == nullptr && sink.get() == gFailedSink && now < gNextOpenTry) {
            return;
        }

        if (!sink->open(_sampleRate, _channelCount)) {
            if (!gOpenFailLogged) {
                NXLOG_W("AudioRenderer", "host audio sink %s failed to open (%u Hz, %u channels); trying again every second", sink->name(),
                        _sampleRate, _channelCount);
            }
            gOpenFailLogged = true;
            gOpenSink.reset();
            gFailedSink = sink.get();
            gNextOpenTry = now + std::chrono::seconds(1);
            return;
        }

        if (gOpenFailLogged) {
            NXLOG_I("AudioRenderer", "host audio sink %s opened (%u Hz, %u channels)", sink->name(), _sampleRate, _channelCount);
        }
        gOpenFailLogged = false;
        gFailedSink = nullptr;

        gOpenSink = sink;
        gOpenRate = _sampleRate;
        gOpenChannels = _channelCount;
    }

    if (!positional.empty()) {
        // [audio] positional: the bus frames go with these frames; dropped if the sink stopped taking them
        if (positional.size() == frames * _positionalChannels && sink->positional_channels() == _positionalChannels)
            sink->write_positional(positional.data(), static_cast<uint32_t>(frames), _positionalChannels);
    }

    sink->write(out.data(), static_cast<uint32_t>(frames));
}

uint32_t HostAudioDevice::GetPositionalChannelCount() {
    std::lock_guard<std::mutex> guard(gSinkMutex);
    std::shared_ptr<::nxrt::audio::AudioSink> sink = ::nxrt::audio::sink();
    // Only a sink this device has open at its rate: a sink about to be (re)opened takes plain frames first.
    if (sink == nullptr || sink != gOpenSink || _sampleRate != gOpenRate || _channelCount != gOpenChannels) return 0;
    return sink->positional_channels();
}

bool HostAudioDevice::AppendPositional(const float* const* bus, uint32_t channels, uint32_t frames) {
    _positional.clear();
    if (channels == 0 || frames == 0 || channels != GetPositionalChannelCount()) return false;
    _positional.resize(static_cast<size_t>(frames) * channels);
    for (uint32_t c = 0; c < channels; c++)
        for (uint32_t s = 0; s < frames; s++) _positional[static_cast<size_t>(s) * channels + c] = bus[c][s] * _volume;
    _positionalChannels = channels;
    return true;
}

int64_t HostAudioDevice::GetQueuedNanoseconds() {
    // Under the mutex AppendBuffer holds while it opens, closes and writes the sink: the sink cannot be reopened under this call.
    std::lock_guard<std::mutex> guard(gSinkMutex);

    if (gOpenSink == nullptr || !gOpenSink->has_device_clock() || !gOpenSink->device_playing() || _sampleRate == 0) {
        return -1;   // nothing written yet, a sink without a clock, or no device playing: the renderer paces itself by the host clock
    }

    return static_cast<int64_t>(gOpenSink->queued_frames()) * 1000000000ll / static_cast<int64_t>(_sampleRate);
}

HostAudioDeviceDriver::HostAudioDeviceDriver()
    : _configuredChannels(::nxrt::config_get_int("audio", "channels", 2) == 6 ? 6u : 2u) {}

std::unique_ptr<IHardwareDevice> HostAudioDeviceDriver::OpenHardwareDevice(uint32_t sampleRate, uint32_t channelCount) {
    return std::make_unique<HostAudioDevice>(sampleRate, channelCount);
}

bool HostAudioDeviceDriver::SupportsChannelCount(uint32_t channelCount) const { return channelCount == _configuredChannels; }

}  // namespace nxrt::audren
