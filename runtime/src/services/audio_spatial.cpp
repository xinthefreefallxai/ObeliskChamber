// SPDX-License-Identifier: GPL-3.0-or-later
// Spatial audio sink ([audio] spatial = true, off by default): plays the game's mix through the Windows spatial audio API
// (ISpatialAudioClient), so the spatial sound format the player picked in Windows (Windows Sonic for Headphones, Dolby Atmos for
// Headphones or for home theatre, DTS) renders it. Each channel of the game's mix becomes one static bed object: stereo goes to
// front left/right; 5.1 ([audio] channels = 6: FL FR FC LFE and the two surrounds) goes to front left/right/centre, LFE and side
// left/right (Windows' 5.1 layout puts the surrounds at the sides, about 110 degrees, where 5.1 mixes expect them). Headphone
// virtualisation needs the 5.1 mix to sound around you; stereo only gets the format's headphone treatment.
//
// When spatial audio can't open (no spatial format on for the device, the device or Windows doesn't support it, a format other than
// 48 kHz float, no free objects), open() logs why and the XAudio2 sink (`fallback`) plays instead, as with spatial = false. While the
// fallback plays, every 5 s a cheap check asks whether a spatial stream is available now; only then (and, after a failure past that
// check, only on another endpoint) is a full open tried, with the fallback still playing until it succeeds. While spatial plays, the
// endpoint is checked once a second ([audio] device, or the default device when it names none) and the stream reopens when it changes
// or Windows invalidates it (the player turns the format off, the device goes away; 1 s without a buffer request counts as that).
// When neither spatial nor the fallback opens (no device at all), both are tried again every 5 s, so the sound comes back with the
// device. Mono Audio ([audio] mono) plays through the fallback while it is on (check_route says why).
//
// Threads: write() is called by the audio renderer; a render thread of ours (MMCSS "Pro Audio", as the renderer's threads) waits on
// the stream's event and fills each object's buffer from a queue of the written frames (about 200 ms at most; write() drops what
// doesn't fit and counts it). queued_frames() is that queue, so the renderer paces itself by it (has_device_clock). The master
// volume applies as on XAudio2: up to 1.0 as a gain, the boost above it through apply_boost's limiter.
//
// [audio] positional = true (on our renderer): the stream opens the 7.1.4 bed (12 static objects: front left/right/centre, LFE, back
// left/right, side left/right and the four top objects) when the format takes it; the game's channels go to the same objects as above
// and the renderer's positional bus (write_positional, 12 channels in that order) is added to all twelve. The bus gets the master volume
// as a gain up to 1.0 (not the boost above it). When the 12 objects can't open, the 6 above open as without positional and the renderer
// pans onto the game's channels instead (positional_channels() is 0).
#include <windows.h>
#include <objbase.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <spatialaudioclient.h>
#include <propidl.h>
#include <avrt.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "nxrt/audio_post.h"
#include "nxrt/audio_sink.h"
#include "nxrt/config.h"
#include "nxrt/log.h"

#pragma comment(lib, "avrt.lib")

namespace nxrt::audio {
namespace {

constexpr uint32_t kRate = 48000;
constexpr uint32_t kMaxQueuedFrames = kRate / 5;  // 200 ms
constexpr int kLostAfterTimeouts = 5;             // 5 waits of 200 ms with no buffer request: the stream is gone

template <class T>
void release(T*& p) {
    if (p) p->Release();
    p = nullptr;
}

std::string narrow(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string out(static_cast<size_t>(n - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, out.data(), n, nullptr, nullptr);
    return out;
}

std::string lower_ascii(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// The endpoint id for [audio] device, chosen as the XAudio2 sink chooses (exact id, else part of a name, case-insensitive), else the
// default endpoint. Empty when there is no output device.
std::wstring wanted_endpoint_id() {
    const std::string want = config_get_str("audio", "device", "default");
    if (!want.empty() && lower_ascii(want) != "default") {
        const std::vector<OutputDevice> devices = list_output_devices();
        for (const OutputDevice& d : devices)
            if (narrow(d.id) == want) return d.id;
        const std::string needle = lower_ascii(want);
        for (const OutputDevice& d : devices)
            if (lower_ascii(d.name).find(needle) != std::string::npos) return d.id;
    }
    return default_output_id();
}

// The object format the spatial stream is asked for: mono 32-bit float at 48 kHz.
WAVEFORMATEX object_format() {
    WAVEFORMATEX f{};
    f.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
    f.nChannels = 1;
    f.nSamplesPerSec = kRate;
    f.wBitsPerSample = 32;
    f.nBlockAlign = 4;
    f.nAvgBytesPerSec = kRate * 4;
    f.cbSize = 0;
    return f;
}

// Activates the spatial audio client on an endpoint (nullptr on failure).
ISpatialAudioClient* activate_client(const std::wstring& id, HRESULT& hr) {
    IMMDeviceEnumerator* en = nullptr;
    hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&en));
    if (FAILED(hr)) return nullptr;
    IMMDevice* dev = nullptr;
    hr = en->GetDevice(id.c_str(), &dev);
    release(en);
    if (FAILED(hr) || !dev) return nullptr;
    ISpatialAudioClient* client = nullptr;
    hr = dev->Activate(__uuidof(ISpatialAudioClient), CLSCTX_INPROC_SERVER, nullptr, reinterpret_cast<void**>(&client));
    release(dev);
    return SUCCEEDED(hr) ? client : nullptr;
}

class SpatialSink : public AudioSink {
  public:
    explicit SpatialSink(std::shared_ptr<AudioSink> fallback) : fallback_(std::move(fallback)) {}
    ~SpatialSink() override { close(); }

    bool open(uint32_t sample_rate, uint32_t channels) override {
        close();
        want_rate_ = sample_rate, want_channels_ = channels;
        {
            std::lock_guard<std::mutex> lk(mu_);
            stats_.sample_rate = sample_rate;
        }
        if (!mono() && try_spatial()) return true;   // Mono Audio: XAudio2 only (see check_route)
        return open_fallback();
    }

    void close() override {
        if (spatial_.load()) end_spatial();
        if (fallback_open_.load()) {
            fallback_open_.store(false);
            fallback_->close();
        }
        want_rate_ = want_channels_ = 0;
    }

    uint32_t write(const int16_t* pcm, uint32_t frames) override {
        std::vector<float> bus;  // [audio] positional: the bus frames for these frames (12 channels), used once
        if (has_pending_.load(std::memory_order_acquire)) {   // only the renderer's thread that left it takes it (audout writes here too)
            std::lock_guard<std::mutex> pl(pending_mu_);
            if (pending_owner_ == std::this_thread::get_id()) {
                bus.swap(pending_);
                has_pending_.store(false, std::memory_order_relaxed);
            }
        }
        check_route();
        if (!spatial_.load()) return fallback_open_.load() ? fallback_->write(pcm, frames) : 0;
        std::lock_guard<std::mutex> lk(mu_);
        stats_.frames_written += frames;
        const uint32_t room = queued_ < kMaxQueuedFrames ? kMaxQueuedFrames - queued_ : 0;
        const uint32_t take = std::min(room, frames);
        queue_.insert(queue_.end(), pcm, pcm + static_cast<size_t>(take) * channels_);
        if (objects_count_ == 12) {  // the bus queue keeps step with the frames' queue: zeros where no bus came
            const size_t n = static_cast<size_t>(take) * 12;
            if (bus.size() >= n) bus_queue_.insert(bus_queue_.end(), bus.begin(), bus.begin() + static_cast<ptrdiff_t>(n));
            else bus_queue_.insert(bus_queue_.end(), n, 0.0f);
        }
        queued_ += take;
        stats_.frames_accepted += take;
        stats_.frames_dropped += frames - take;
        stats_.queued_peak_frames = std::max(stats_.queued_peak_frames, queued_);
        return take;
    }

    uint32_t positional_channels() override { return spatial_.load() && objects_count_ == 12 ? 12u : 0u; }

    // Kept for the next write() from the same thread (the renderer's device calls both on its thread, under the device's lock).
    void write_positional(const float* bus, uint32_t frames, uint32_t channels) override {
        if (channels != 12) return;
        std::lock_guard<std::mutex> pl(pending_mu_);
        pending_.assign(bus, bus + static_cast<size_t>(frames) * channels);
        pending_owner_ = std::this_thread::get_id();
        has_pending_.store(true, std::memory_order_release);
    }

    uint32_t queued_frames() override {
        if (!spatial_.load()) return fallback_open_.load() ? fallback_->queued_frames() : 0;
        std::lock_guard<std::mutex> lk(mu_);
        return queued_;
    }

    bool has_device_clock() const override { return true; }  // both the spatial stream and XAudio2 drain at the device's rate
    bool device_playing() override {  // the spatial stream (not lost), else the fallback's device
        if (spatial_.load()) return !lost_.load(std::memory_order_relaxed);
        return fallback_open_.load() && fallback_->device_playing();
    }
    const char* name() const override { return "spatial"; }

    // Counters of both paths together, so the stats logger's differences stay monotonic across a switch.
    SinkStats stats() override {
        SinkStats s;
        {
            std::lock_guard<std::mutex> lk(mu_);
            s = stats_;
            s.queued_low_frames = low_ == 0xffffffffu ? 0 : low_;
        }
        if (fallback_) {
            const SinkStats f = fallback_->stats();
            s.frames_written += f.frames_written, s.frames_accepted += f.frames_accepted, s.frames_dropped += f.frames_dropped;
            s.underruns += f.underruns;
            s.queued_peak = std::max(s.queued_peak, f.queued_peak);
            s.queued_peak_frames = std::max(s.queued_peak_frames, f.queued_peak_frames);
            if (!spatial_.load()) s.queued_low_frames = f.queued_low_frames;
        }
        return s;
    }

  private:
    bool open_fallback() {
        if (!fallback_) return false;
        const bool ok = fallback_->open(want_rate_, want_channels_);
        fallback_open_.store(ok);
        if (ok) {   // the fallback set its status line: say why spatial isn't playing
            const std::string why = mono() ? std::string("Mono Audio is on") : last_why_;
            if (!why.empty()) set_output_status(output_status() + "; spatial off: " + why);
        }
        next_try_ms_ = GetTickCount64() + 5000;
        return ok;
    }

    // Opens the spatial stream for the wanted format on the wanted endpoint. On success the fallback is closed; on failure it is left
    // as it is (still playing, if it was).
    bool try_spatial() {
        std::string why;
        const std::wstring id = wanted_endpoint_id();
        if (open_spatial(id, why)) {
            if (fallback_open_.load()) {
                fallback_open_.store(false);
                fallback_->close();
            }
            failed_id_.clear();
            last_why_.clear();
            set_output_status(objects_count_ == 12 ? "Windows spatial audio, 7.1.4 bed (positional)"
                                                    : want_channels_ == 6 ? "Windows spatial audio, 5.1" : "Windows spatial audio, stereo");
            NXLOG_I("audio", "spatial: opened %u Hz, %u channels as %u bed objects (Windows spatial audio)%s", want_rate_, want_channels_,
                    objects_count_, objects_count_ == 12 ? ", with the positional bus on the 7.1.4 bed" : "");
            return true;
        }
        failed_id_ = id;
        if (why != last_why_) NXLOG_I("audio", "spatial: not available (%s); playing through %s", why.c_str(), fallback_ ? fallback_->name() : "nothing");
        last_why_ = why;
        return false;
    }

    // Called on each write(), acts at most once a second (5 s on the fallback, or with nothing open).
    void check_route() {
        if (!want_rate_) return;
        const ULONGLONG now = GetTickCount64();
        // [audio] mono (Mono Audio in Recomp Options) is applied by the XAudio2 sink only: Windows spatial audio would place the bed
        // objects apart again (and its headphone rendering differs per ear even for equal objects). So while it is on, play through
        // the fallback; when it goes off, the fallback check below opens spatial again within 5 s.
        const bool mono_on = mono();
        if (mono_on && spatial_.load()) {
            NXLOG_I("audio", "spatial: Mono Audio is on; playing through %s instead", fallback_ ? fallback_->name() : "nothing");
            end_spatial();
            open_fallback();
            return;
        }
        if (spatial_.load()) {
            const bool lost = lost_.load(std::memory_order_relaxed);
            if (!lost && now < next_check_ms_) return;
            next_check_ms_ = now + 1000;
            const std::wstring id = lost ? std::wstring{} : wanted_endpoint_id();
            if (!lost && id == opened_id_) return;
            NXLOG_I("audio", "spatial: %s; reopening", lost ? "the stream was invalidated (spatial format or device changed)" : "the output device changed");
            end_spatial();
            if (!try_spatial()) open_fallback();
            return;
        }
        if (now < next_try_ms_) return;
        next_try_ms_ = now + 5000;
        const std::wstring id = wanted_endpoint_id();
        if (id.empty()) return;  // no output device at all: look again in 5 s
        if (!fallback_open_.load()) {
            // Neither path plays (spatial and the fallback both failed, e.g. the headset was unplugged): try both again, so the sound
            // comes back when a device returns.
            if (mono_on || !try_spatial()) open_fallback();
            return;
        }
        if (mono_on) return;
        // Past the availability check the last try failed for a reason a format switch doesn't change: retry only on another endpoint.
        if (id == failed_id_ && last_failed_past_availability_) return;
        HRESULT hr = S_OK;
        ISpatialAudioClient* client = activate_client(id, hr);
        const bool available = client && client->IsSpatialAudioStreamAvailable(__uuidof(ISpatialAudioObjectRenderStream), nullptr) == S_OK;
        release(client);
        if (available) try_spatial();
    }

    bool open_spatial(const std::wstring& id, std::string& why) {
        last_failed_past_availability_ = false;
        if (want_rate_ != kRate || (want_channels_ != 2 && want_channels_ != 6)) {
            why = "the game's output is " + std::to_string(want_rate_) + " Hz, " + std::to_string(want_channels_) + " channels";
            return false;
        }
        if (id.empty()) {
            why = "no output device";
            return false;
        }
        const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (com == RPC_E_CHANGED_MODE) {  // a single-threaded apartment: the stream would be used from our thread unmarshalled
            why = "the audio thread is in a single-threaded COM apartment";
            return false;
        }
        if (FAILED(com)) {
            why = "CoInitializeEx failed";
            return false;
        }
        com_thread_ = GetCurrentThreadId(), com_owned_ = true;
        auto fail = [&](const char* what, HRESULT hr) {
            char buf[160];
            std::snprintf(buf, sizeof(buf), "%s, 0x%08lx", what, static_cast<unsigned long>(hr));
            why = buf;
            teardown();
            return false;
        };

        HRESULT hr = S_OK;
        client_ = activate_client(id, hr);
        if (!client_) return fail("the device has no spatial audio client", hr);
        hr = client_->IsSpatialAudioStreamAvailable(__uuidof(ISpatialAudioObjectRenderStream), nullptr);
        if (hr != S_OK) return fail("no spatial sound format is on for this device in Windows", hr);
        last_failed_past_availability_ = true;
        format_ = object_format();
        hr = client_->IsAudioObjectFormatSupported(&format_);
        if (hr != S_OK) return fail("the spatial format doesn't take 48 kHz float objects", hr);

        event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!event_) return fail("CreateEvent failed", HRESULT_FROM_WIN32(GetLastError()));
        // [audio] positional: the 7.1.4 bed first; when it doesn't open, the game's channels alone (as without positional).
        if (positional_bed_wanted()) {
            hr = activate_objects(12);
            if (SUCCEEDED(hr)) return started(id, fail);
            NXLOG_I("audio", "spatial: the 7.1.4 bed for the positional bus didn't open (0x%08lx); the game's channels only",
                    static_cast<unsigned long>(hr));
            release_objects();
        }
        hr = activate_objects(want_channels_);
        if (FAILED(hr)) return fail(stream_ ? "ActivateSpatialAudioObject failed" : "ActivateSpatialAudioStream failed", hr);
        return started(id, fail);
    }

    // The game's channel c goes to object game_object_[c] (the bed's FL FR FC LFE and the sides).
    static constexpr AudioObjectType kTypes12[12] = {
        AudioObjectType_FrontLeft,    AudioObjectType_FrontRight,    AudioObjectType_FrontCenter, AudioObjectType_LowFrequency,
        AudioObjectType_BackLeft,     AudioObjectType_BackRight,     AudioObjectType_SideLeft,    AudioObjectType_SideRight,
        AudioObjectType_TopFrontLeft, AudioObjectType_TopFrontRight, AudioObjectType_TopBackLeft, AudioObjectType_TopBackRight};

    // Activates the stream with `count` static objects: 12 (the 7.1.4 bed above) or the game's 2 or 6 channels.
    HRESULT activate_objects(uint32_t count) {
        static constexpr AudioObjectType types6[6] = {AudioObjectType_FrontLeft, AudioObjectType_FrontRight, AudioObjectType_FrontCenter,
                                                      AudioObjectType_LowFrequency, AudioObjectType_SideLeft, AudioObjectType_SideRight};
        static constexpr uint32_t on12[6] = {0, 1, 2, 3, 6, 7};
        static constexpr Speaker roles6[6] = {Speaker::FL, Speaker::FR, Speaker::FC, Speaker::LFE, Speaker::SL, Speaker::SR};
        const AudioObjectType* types = count == 12 ? kTypes12 : types6;
        for (uint32_t c = 0; c < count; c++) object_role_[c] = count == 12 ? static_cast<Speaker>(c) : roles6[c];   // kTypes12 is Speaker's order
        UINT32 mask = 0;
        for (uint32_t c = 0; c < count; c++) mask |= types[c];
        for (uint32_t c = 0; c < 6; c++) game_object_[c] = count == 12 ? on12[c] : c;
        SpatialAudioObjectRenderStreamActivationParams p{};
        p.ObjectFormat = &format_;
        p.StaticObjectTypeMask = static_cast<AudioObjectType>(mask);
        p.MinDynamicObjectCount = 0;
        p.MaxDynamicObjectCount = 0;
        p.Category = AudioCategory_GameEffects;
        p.EventHandle = event_;
        p.NotifyObject = nullptr;
        PROPVARIANT pv;
        PropVariantInit(&pv);
        pv.vt = VT_BLOB;
        pv.blob.cbSize = sizeof(p);
        pv.blob.pBlobData = reinterpret_cast<BYTE*>(&p);
        HRESULT hr = client_->ActivateSpatialAudioStream(&pv, __uuidof(ISpatialAudioObjectRenderStream), reinterpret_cast<void**>(&stream_));
        if (FAILED(hr)) return hr;
        for (uint32_t c = 0; c < count; c++) {
            hr = stream_->ActivateSpatialAudioObject(types[c], &objects_[c]);
            if (FAILED(hr)) return hr;
        }
        objects_count_ = count;
        return S_OK;
    }

    void release_objects() {
        for (ISpatialAudioObject*& o : objects_) release(o);
        release(stream_);
        objects_count_ = 0;
    }

    template <class Fail>
    bool started(const std::wstring& id, Fail& fail) {
        HRESULT hr = S_OK;
        {
            std::lock_guard<std::mutex> lk(mu_);
            queue_.clear();
            bus_queue_.clear();
            queued_ = 0;
            channels_ = want_channels_;
            started_ = false;
            starved_ = false;
        }
        boost_ = BoostLimiter{};
        post_ = PostState{};
        post_.virtualized = true;   // Windows renders for headphones itself: no crossfeed
        set_output_roles(object_role_, objects_count_);
        lost_.store(false);
        stop_.store(false);
        hr = stream_->Start();
        if (FAILED(hr)) return fail("stream Start failed", hr);
        thread_ = std::thread([this] { render_loop(); });
        opened_id_ = id;
        next_check_ms_ = GetTickCount64() + 1000;
        spatial_.store(true);
        return true;
    }

    // Logs the spatial path's stats line and tears the stream down.
    void end_spatial() {
        spatial_.store(false);
        teardown();
        NXLOG_I("audio", "%s", format_stats("spatial", stats()).c_str());
    }

    void teardown() {
        stop_.store(true);
        if (event_) SetEvent(event_);
        if (thread_.joinable()) thread_.join();
        if (stream_) stream_->Stop();
        release_objects();
        release(client_);
        if (event_) CloseHandle(event_), event_ = nullptr;
        if (com_owned_ && com_thread_ == GetCurrentThreadId()) CoUninitialize();
        com_owned_ = false;
    }

    void render_loop() {
        const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        DWORD task = 0;
        HANDLE mm = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task);
        if (mm) AvSetMmThreadPriority(mm, AVRT_PRIORITY_HIGH);
        else SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
        std::vector<int16_t> chunk;
        std::vector<float> bus;  // [audio] positional: the bus frames for this chunk (12 per frame)
        std::vector<float> mix;  // with audio_post options on: every object's frames, interleaved
        int timeouts = 0;
        while (!stop_.load()) {
            if (WaitForSingleObject(event_, 200) != WAIT_OBJECT_0) {
                if (++timeouts >= kLostAfterTimeouts) {
                    lost_.store(true);  // the event stopped (device gone): write() reopens
                    break;
                }
                continue;
            }
            timeouts = 0;
            if (stop_.load()) break;
            UINT32 dynamic = 0, frames = 0;
            HRESULT hr = stream_->BeginUpdatingAudioObjects(&dynamic, &frames);
            if (FAILED(hr)) {
                lost_.store(true);  // invalidated (SPTLAUDCLNT_E_RESOURCES_INVALIDATED and the like): write() reopens
                break;
            }
            uint32_t have = 0;
            {
                std::lock_guard<std::mutex> lk(mu_);
                have = std::min<uint32_t>(frames, queued_);
                const auto n = static_cast<ptrdiff_t>(have) * channels_;
                chunk.assign(queue_.begin(), queue_.begin() + n);
                queue_.erase(queue_.begin(), queue_.begin() + n);
                if (objects_count_ == 12) {
                    const auto b = static_cast<ptrdiff_t>(have) * 12;
                    bus.assign(bus_queue_.begin(), bus_queue_.begin() + b);
                    bus_queue_.erase(bus_queue_.begin(), bus_queue_.begin() + b);
                }
                queued_ -= have;
                if (have > 0) started_ = true;
                // One underrun per starved stretch, as XAudio2 counts them.
                const bool short_now = started_ && have < frames;
                if (short_now && !starved_) stats_.underruns++;
                starved_ = short_now;
                if (started_) low_ = std::min(low_, queued_);
            }
            const float v = effective_volume();
            if (v > 1.0f && have > 0) apply_boost(chunk.data(), have, channels_, v, kRate, boost_);
            const float gain = std::min(v, 1.0f) / 32768.0f;
            if (post_active()) {   // balance, levels, night mode, speaker test (audio_post.h): all objects together, in 16-bit scale,
                                   // before the volume (up to 1.0) as on XAudio2, where the voice volume comes after them
                const uint32_t no = objects_count_;
                mix.assign(static_cast<size_t>(frames) * no, 0.0f);
                for (uint32_t s = 0; s < have && s < frames; s++) {
                    float* m = mix.data() + static_cast<size_t>(s) * no;
                    for (uint32_t c = 0; c < channels_; c++) m[game_object_[c]] = chunk[static_cast<size_t>(s) * channels_ + c];
                    if (no == 12)
                        for (uint32_t o = 0; o < 12; o++) m[o] += bus[static_cast<size_t>(s) * 12 + o];
                }
                apply_post(mix.data(), frames, no, object_role_, kRate, post_);
                for (uint32_t o = 0; o < no; o++) {
                    BYTE* buf = nullptr;
                    UINT32 len = 0;
                    if (FAILED(objects_[o]->GetBuffer(&buf, &len)) || !buf) continue;
                    float* out = reinterpret_cast<float*>(buf);
                    const uint32_t n = std::min<uint32_t>(frames, len / sizeof(float));
                    for (uint32_t s = 0; s < n; s++) out[s] = mix[static_cast<size_t>(s) * no + o] * gain;
                }
            } else {
                for (uint32_t o = 0; o < objects_count_; o++) {
                    BYTE* buf = nullptr;
                    UINT32 len = 0;
                    if (FAILED(objects_[o]->GetBuffer(&buf, &len)) || !buf) continue;
                    float* out = reinterpret_cast<float*>(buf);
                    const uint32_t n = std::min<uint32_t>(frames, len / sizeof(float));
                    for (uint32_t s = 0; s < n; s++) out[s] = 0.0f;
                    for (uint32_t c = 0; c < channels_; c++)  // the game's channels on their objects
                        if (game_object_[c] == o)
                            for (uint32_t s = 0; s < n && s < have; s++) out[s] = chunk[static_cast<size_t>(s) * channels_ + c] * gain;
                    if (objects_count_ == 12)  // [audio] positional: the bus on all twelve
                        for (uint32_t s = 0; s < n && s < have; s++) out[s] += bus[static_cast<size_t>(s) * 12 + o] * gain;
                }
            }
            hr = stream_->EndUpdatingAudioObjects();
            if (FAILED(hr)) {
                lost_.store(true);
                break;
            }
        }
        if (mm) AvRevertMmThreadCharacteristics(mm);
        if (com == S_OK || com == S_FALSE) CoUninitialize();
    }

    std::shared_ptr<AudioSink> fallback_;
    std::atomic<bool> fallback_open_{false};
    std::atomic<bool> spatial_{false};
    std::string last_why_;
    bool last_failed_past_availability_ = false;
    std::wstring failed_id_, opened_id_;
    uint32_t want_rate_ = 0, want_channels_ = 0;
    ULONGLONG next_try_ms_ = 0, next_check_ms_ = 0;

    ISpatialAudioClient* client_ = nullptr;
    ISpatialAudioObjectRenderStream* stream_ = nullptr;
    ISpatialAudioObject* objects_[12] = {};
    uint32_t objects_count_ = 0;     // objects open: the game's channel count, or 12 (the 7.1.4 bed for [audio] positional)
    uint32_t game_object_[6] = {};   // the object each game channel plays on
    std::vector<float> pending_;     // [audio] positional: the bus frames for the next write() from pending_owner_ (under pending_mu_)
    std::mutex pending_mu_;
    std::thread::id pending_owner_;
    std::atomic<bool> has_pending_{false};
    WAVEFORMATEX format_{};
    HANDLE event_ = nullptr;
    bool com_owned_ = false;
    DWORD com_thread_ = 0;
    std::thread thread_;
    std::atomic<bool> stop_{false}, lost_{false};
    BoostLimiter boost_;  // render thread only
    PostState post_;      // render thread only
    Speaker object_role_[12] = {};   // what each open object plays (audio_post)

    std::mutex mu_;  // the queue and the counters below
    std::deque<int16_t> queue_;  // interleaved frames written and not yet played
    std::deque<float> bus_queue_;  // [audio] positional: the bus frames that go with them (12 per frame), when 12 objects are open
    uint32_t queued_ = 0;
    uint32_t channels_ = 2;
    bool started_ = false, starved_ = false;
    uint32_t low_ = 0xffffffffu;
    SinkStats stats_;
};

}  // namespace

std::shared_ptr<AudioSink> make_spatial_sink(std::shared_ptr<AudioSink> fallback) { return std::make_shared<SpatialSink>(std::move(fallback)); }

}  // namespace nxrt::audio
