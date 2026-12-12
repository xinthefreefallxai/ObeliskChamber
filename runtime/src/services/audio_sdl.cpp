// SPDX-License-Identifier: GPL-3.0-or-later
// SDL3 host sink: the AudioSink of Linux (the counterpart of the XAudio2 sink of Windows, src/services/audio_xaudio2.cpp). Plays the guest's
// interleaved int16 PCM on the output device chosen by [audio] device (the default device unless it names another one).
// Design: one SDL_AudioStream bound to a playback device (SDL_OpenAudioDeviceStream). write() puts the frames into the stream (SDL converts
// and mixes them on its own audio thread, and turns 5.1 into whatever the device has: stereo, 5.1 or 7.1 speakers use SDL's channel maps).
// Stereo is 2 channels, 5.1 is 6 channels in the order of WAVE_FORMAT_EXTENSIBLE mask 0x3F (FL FR FC LFE BL BR), which is SDL's order too.
// queued_frames() is what the stream holds not yet pulled by the device; the sink has a device clock (the stream drains at the device
// rate). A pull callback (on SDL's audio thread) counts underruns: the device asked for data and the stream held none. When the device
// already holds more than kMaxQueuedFrames, write() drops the rest and reports how many frames it accepted, so the caller never blocks.
// The master volume ([audio] volume up to 1.0) is the stream gain, re-applied whenever it changes; above 1.0 the gain stays at 1.0 and the
// rest is applied to the copied samples by apply_boost (a peak limiter, so the boost never clips).
// Opened on the default device, SDL itself moves the stream when the system default changes. A named device that disappears (unplugged),
// or an [audio] device that a menu changed, makes write() open the sink again (checked once a second).
// Built only when the runtime is configured with SDL3 (NXRT_HAVE_SDL_AUDIO, set by CMake for the Linux graphics build); without it
// make_sdl_sink() reports "unavailable" and the null sink is used.
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "nxrt/audio_sink.h"
#include "nxrt/config.h"
#include "nxrt/log.h"

#if defined(NXRT_HAVE_SDL_AUDIO) && NXRT_HAVE_SDL_AUDIO
#include <SDL3/SDL.h>

namespace nxrt::audio {
namespace {

// A little over a second of 48 kHz audio: the guest keeps about 40 ms queued ([audio] out_latency_ms), so this is only a safety bound.
constexpr uint32_t kMaxQueuedFrames = 64 * 1024;
// The device buffer in frames: about 10 ms at 48 kHz, what the XAudio2 engine runs at. A user's SDL_AUDIO_DEVICE_SAMPLE_FRAMES wins.
constexpr const char* kDeviceSampleFrames = "512";

std::string lower_ascii(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

uint64_t now_ms() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

// Keeps the SDL audio subsystem initialised while an object lives (SDL counts the references).
struct AudioSubsystem {
    bool ok = false;
    AudioSubsystem() { ok = SDL_InitSubSystem(SDL_INIT_AUDIO); }
    ~AudioSubsystem() {
        if (ok) SDL_QuitSubSystem(SDL_INIT_AUDIO);
    }
    AudioSubsystem(const AudioSubsystem&) = delete;
    AudioSubsystem& operator=(const AudioSubsystem&) = delete;
};

struct Device {
    SDL_AudioDeviceID id = 0;
    std::string name;
};

std::vector<Device> playback_devices() {
    std::vector<Device> out;
    int n = 0;
    SDL_AudioDeviceID* ids = SDL_GetAudioPlaybackDevices(&n);
    if (!ids) return out;
    for (int i = 0; i < n; i++) {
        const char* name = SDL_GetAudioDeviceName(ids[i]);
        out.push_back({ids[i], name ? name : ""});
    }
    SDL_free(ids);
    return out;
}

// The device [audio] device asks for. "default" (or empty) is the default device (id 0). Otherwise an exact name wins, then the first
// device whose name contains the text (ASCII case-insensitive). No match: a warning and the default.
SDL_AudioDeviceID pick_device(const std::vector<Device>& devices, const std::string& want) {
    if (want.empty() || lower_ascii(want) == "default") return 0;
    for (const Device& d : devices)
        if (d.name == want) return d.id;
    const std::string needle = lower_ascii(want);
    for (const Device& d : devices)
        if (lower_ascii(d.name).find(needle) != std::string::npos) return d.id;
    NXLOG_W("audio", "sdl: [audio] device = %s matches no output device; using the default device", want.c_str());
    return 0;
}

class SdlSink final : public AudioSink {
public:
    ~SdlSink() override { close(); }

    bool open(uint32_t sample_rate, uint32_t channels) override;
    void close() override;
    uint32_t write(const int16_t* pcm, uint32_t frames) override;
    uint32_t queued_frames() override;
    bool has_device_clock() const override { return true; }
    const char* name() const override { return "sdl"; }
    SinkStats stats() override;

private:
    void close_device();      // close() without forgetting the format, so the device can be opened again
    void follow_device();     // write thread, once a second: opens the device again when it was lost or [audio] device changed
    uint32_t submit(const int16_t* pcm, uint32_t frames);
    void note_queue_frames(bool playing) noexcept;
    static void SDLCALL on_pull(void* user, SDL_AudioStream* stream, int additional, int total);

    std::unique_ptr<AudioSubsystem> subsystem_;
    SDL_AudioStream* stream_ = nullptr;
    SDL_AudioDeviceID physical_ = 0;       // the device opened by name (0: the default device)
    uint32_t want_rate_ = 0, want_channels_ = 0;   // the format the caller opened (0: closed by the caller)
    std::string opened_want_;              // [audio] device when the device was opened
    uint64_t next_device_check_ms_ = 0;
    uint32_t channels_ = 0;
    uint32_t rate_ = 48000;
    float applied_volume_ = 1.0f;          // the gain last set on the stream (write thread)
    BoostLimiter boost_;                   // volume above 1.0 (write thread)
    std::vector<int16_t> scratch_;         // the copy that apply_boost works on (write thread)

    std::mutex mu_;                        // keeps stream_ alive while queued_frames() reads it from another thread (the stats logger)

    // Counters for stats(). They are not reset by open().
    std::atomic<uint64_t> frames_written_{0};
    std::atomic<uint64_t> frames_accepted_{0};
    std::atomic<uint64_t> frames_dropped_{0};
    std::atomic<uint64_t> underruns_{0};
    std::atomic<uint64_t> submitted_frames_{0};          // frames put into the stream since open()
    std::atomic<uint32_t> queue_peak_frames_{0};
    std::atomic<uint32_t> queue_low_frames_{0xffffffffu};
    std::atomic<bool> started_{false};   // frames have been put since open()
    std::atomic<bool> starved_{false};   // the device is out of data now; an underrun is counted once per such stretch
};

// SDL's audio thread: the device wants more data. An empty stream at that moment is an underrun.
void SDLCALL SdlSink::on_pull(void* user, SDL_AudioStream* stream, int additional, int total) {
    auto* self = static_cast<SdlSink*>(user);
    if (additional <= 0 || !self->started_.load(std::memory_order_relaxed)) return;
    if (SDL_GetAudioStreamQueued(stream) <= 0) {
        if (!self->starved_.exchange(true)) self->underruns_.fetch_add(1, std::memory_order_relaxed);
    } else {
        self->starved_.store(false, std::memory_order_relaxed);
    }
}

bool SdlSink::open(uint32_t sample_rate, uint32_t channels) {
    close_device();
    if (channels != 2 && channels != 6) {
        NXLOG_W("audio", "sdl: %u channels not supported (2 or 6)", channels);
        return false;
    }
    if (sample_rate < 8000 || sample_rate > 192000) {
        NXLOG_W("audio", "sdl: sample rate %u out of range", sample_rate);
        return false;
    }
    want_rate_ = sample_rate;
    want_channels_ = channels;

    auto sub = std::make_unique<AudioSubsystem>();
    if (!sub->ok) {
        NXLOG_W("audio", "sdl: audio subsystem unavailable: %s", SDL_GetError());
        return false;
    }
    SDL_SetHintWithPriority(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES, kDeviceSampleFrames, SDL_HINT_DEFAULT);   // the environment overrides it

    const std::vector<Device> devices = playback_devices();
    if (devices.empty()) NXLOG_I("audio", "sdl: no output devices");
    const SDL_AudioDeviceID default_dev = SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK;
    const char* default_name = SDL_GetAudioDeviceName(default_dev);
    for (const Device& d : devices)
        NXLOG_I("audio", "sdl: output device%s: %s", default_name && d.name == default_name ? " (default)" : "", d.name.c_str());
    opened_want_ = config_get_str("audio", "device", "default");
    physical_ = pick_device(devices, opened_want_);

    SDL_AudioSpec spec{};
    spec.format = SDL_AUDIO_S16;
    spec.channels = static_cast<int>(channels);
    spec.freq = static_cast<int>(sample_rate);
    started_.store(false);
    starved_.store(false);
    submitted_frames_.store(0);
    SDL_AudioStream* s = SDL_OpenAudioDeviceStream(physical_ ? physical_ : default_dev, &spec, &SdlSink::on_pull, this);
    if (!s && physical_) {
        NXLOG_W("audio", "sdl: the chosen output device failed (%s); using the default device", SDL_GetError());
        physical_ = 0;
        s = SDL_OpenAudioDeviceStream(default_dev, &spec, &SdlSink::on_pull, this);
    }
    if (!s) {
        NXLOG_W("audio", "sdl: no audio output device (%s)", SDL_GetError());
        return false;
    }
    applied_volume_ = std::min(effective_volume(), 1.0f);
    SDL_SetAudioStreamGain(s, applied_volume_);
    boost_ = BoostLimiter{};
    if (!SDL_ResumeAudioStreamDevice(s)) {   // the device starts paused
        NXLOG_W("audio", "sdl: cannot start the output device (%s)", SDL_GetError());
        SDL_DestroyAudioStream(s);
        return false;
    }
    {
        std::lock_guard<std::mutex> lk(mu_);
        stream_ = s;
    }
    subsystem_ = std::move(sub);
    channels_ = channels;
    rate_ = sample_rate;
    NXLOG_I("audio", "sdl: opened %u Hz, %u channels, volume %.2f (driver %s)", sample_rate, channels, effective_volume(),
            SDL_GetCurrentAudioDriver() ? SDL_GetCurrentAudioDriver() : "?");
    return true;
}

void SdlSink::close() {
    want_rate_ = want_channels_ = 0;
    close_device();
}

void SdlSink::close_device() {
    SDL_AudioStream* s = nullptr;
    {
        std::lock_guard<std::mutex> lk(mu_);
        s = stream_;
        stream_ = nullptr;
    }
    if (s) {
        NXLOG_I("audio", "%s", format_stats(name(), stats()).c_str());
        started_.store(false);
        SDL_DestroyAudioStream(s);   // also closes the device it opened; waits for the pull callback to leave
    }
    subsystem_.reset();
    channels_ = 0;
}

void SdlSink::follow_device() {
    if (!want_rate_) return;
    const uint64_t now = now_ms();
    if (now < next_device_check_ms_) return;
    next_device_check_ms_ = now + 1000;
    const bool lost = !stream_ || (physical_ && !SDL_GetAudioDeviceName(physical_));   // !stream_: an earlier attempt found no device
    const bool chosen = config_get_str("audio", "device", "default") != opened_want_;   // a menu picked another device ([audio] device)
    if (!lost && !chosen) return;
    NXLOG_I("audio", "sdl: %s: opening the output device again", lost ? "the output device was lost" : "another output device was chosen");
    open(want_rate_, want_channels_);
}

uint32_t SdlSink::write(const int16_t* pcm, uint32_t frames) {
    follow_device();
    const uint32_t accepted = (pcm && frames) ? submit(pcm, frames) : 0;
    frames_written_.fetch_add(frames, std::memory_order_relaxed);
    frames_accepted_.fetch_add(accepted, std::memory_order_relaxed);
    frames_dropped_.fetch_add(frames - accepted, std::memory_order_relaxed);
    return accepted;
}

uint32_t SdlSink::submit(const int16_t* pcm, uint32_t frames) {
    SDL_AudioStream* s = stream_;   // only this thread replaces it (open/close run on the write thread or under the caller's own order)
    if (!s) return 0;
    const float boost = effective_volume();   // > 1: the software part of the volume, below
    const float volume = std::min(boost, 1.0f);
    if (volume != applied_volume_) {
        SDL_SetAudioStreamGain(s, volume);
        applied_volume_ = volume;
    }
    const size_t ch = channels_;
    const uint32_t queued = queued_frames();
    if (queued >= kMaxQueuedFrames) return 0;
    const uint32_t n = std::min(frames, kMaxQueuedFrames - queued);
    const int16_t* src = pcm;
    if (boost > 1.0f) {
        scratch_.assign(pcm, pcm + static_cast<size_t>(n) * ch);
        apply_boost(scratch_.data(), n, static_cast<uint32_t>(ch), boost, rate_, boost_);
        src = scratch_.data();
    } else {
        boost_ = BoostLimiter{};
    }
    if (!SDL_PutAudioStreamData(s, src, static_cast<int>(n * ch * sizeof(int16_t)))) return 0;
    started_.store(true);
    starved_.store(false);
    submitted_frames_.fetch_add(n, std::memory_order_relaxed);
    note_queue_frames(false);
    return n;
}

void SdlSink::note_queue_frames(bool playing) noexcept {
    const uint32_t q = queued_frames();
    uint32_t peak = queue_peak_frames_.load(std::memory_order_relaxed);
    while (q > peak && !queue_peak_frames_.compare_exchange_weak(peak, q, std::memory_order_relaxed)) {
    }
    if (playing && q > 0 && submitted_frames_.load(std::memory_order_relaxed) > rate_ / 2 + q) {   // not the start-up fill
        uint32_t low = queue_low_frames_.load(std::memory_order_relaxed);
        while (q < low && !queue_low_frames_.compare_exchange_weak(low, q, std::memory_order_relaxed)) {
        }
    }
}

uint32_t SdlSink::queued_frames() {
    std::lock_guard<std::mutex> lk(mu_);
    if (!stream_ || channels_ == 0) return 0;
    const int bytes = SDL_GetAudioStreamQueued(stream_);
    return bytes > 0 ? static_cast<uint32_t>(bytes) / (channels_ * 2) : 0u;
}

SinkStats SdlSink::stats() {
    // The periodic stats thread samples the queue through here: it is where the low-water mark sees the playing device.
    if (started_.load(std::memory_order_relaxed)) note_queue_frames(true);
    SinkStats s;
    s.frames_written = frames_written_.load(std::memory_order_relaxed);
    s.frames_accepted = frames_accepted_.load(std::memory_order_relaxed);
    s.frames_dropped = frames_dropped_.load(std::memory_order_relaxed);
    s.underruns = underruns_.load(std::memory_order_relaxed);
    s.queued_peak = 0;
    s.queued_peak_frames = queue_peak_frames_.load(std::memory_order_relaxed);
    const uint32_t low = queue_low_frames_.load(std::memory_order_relaxed);
    s.queued_low_frames = low == 0xffffffffu ? 0 : low;
    s.sample_rate = rate_;
    return s;
}

}  // namespace

std::shared_ptr<AudioSink> make_sdl_sink() { return std::make_shared<SdlSink>(); }

}  // namespace nxrt::audio

#else   // built without SDL3: no sink

namespace nxrt::audio {
std::shared_ptr<AudioSink> make_sdl_sink() { return nullptr; }
}  // namespace nxrt::audio

#endif
