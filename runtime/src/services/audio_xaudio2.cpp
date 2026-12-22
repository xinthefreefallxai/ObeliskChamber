// SPDX-License-Identifier: GPL-3.0-or-later
// XAudio2 host sink (S3c): an AudioSink that plays the guest's interleaved int16 PCM on the output device chosen by
// [audio] device (the default device unless it names another one).
// The engine, a mastering voice and one source voice are created in open(); write() copies the caller's frames into a small pool
// of buffers and submits them; the voice callback (OnBufferEnd, on XAudio2's audio thread) returns the buffer to the pool. When the
// device already holds kMaxQueued buffers, or the pool is empty, write() drops the rest and reports how many frames it accepted, so
// the caller never blocks. The voice callback also counts underruns (OnVoiceProcessingPassStart with nothing queued). The source
// voice carries the process master volume ([audio] volume), re-applied whenever it changes; above 1.0 the voice stays at 1.0 and the rest
// is applied to the copied samples by apply_boost (a peak limiter, so the boost never clips).
// XAudio2 stays on the endpoint it opened: when that endpoint goes away (headphones disconnect; the engine reports a critical error) or,
// with [audio] device = default, the default endpoint becomes another one, write() opens the device again (checked once a second).
#include <windows.h>
#include <objbase.h>
#include <mmreg.h>
#include <xaudio2.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "audio_gap_fade.h"
#include "nxrt/audio_post.h"
#include "nxrt/audio_sink.h"
#include "nxrt/config.h"
#include "nxrt/log.h"

#pragma comment(lib, "xaudio2.lib")

namespace nxrt::audio {
namespace {

// audout submits each guest buffer as its own voice buffer (often 5-10 ms each) and keeps the guest's queue plus [audio] out_latency_ms in
// the voice, so the pool holds far more buffers than the queue normally needs.
constexpr uint32_t kSlots = 64;          // buffers in the pool
constexpr uint32_t kSlotFrames = 1024;   // frames per buffer (about 21 ms at 48 kHz)
constexpr UINT32 kMaxQueued = 60;        // beyond this many queued buffers write() drops the new frames (below XAUDIO2_MAX_QUEUED_BUFFERS)

// KSDATAFORMAT_SUBTYPE_PCM (ksmedia.h), spelled out so the link needs no ksguid.lib.
constexpr GUID kSubtypePcm = {0x00000001, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
// SPEAKER_5POINT1: FRONT_LEFT | FRONT_RIGHT | FRONT_CENTER | LOW_FREQUENCY | BACK_LEFT | BACK_RIGHT.
constexpr DWORD kChannelMask51 = 0x3F;
// SPEAKER_7POINT1_SURROUND: the 5.1 speakers plus SIDE_LEFT (0x200) | SIDE_RIGHT (0x400).
constexpr DWORD kChannelMask71 = 0x63F;

// [audio] upmix = 7.1 (off by default): the game's 5.1 mix on a 7.1 device. XAudio2's own matrix sends the 5.1 back channels to the
// back speakers only and leaves the side speakers silent; this spreads each surround channel over its side and back speaker at equal
// power (0.7071 each), and passes the front, centre and LFE through. Any other device layout is left to XAudio2.
bool apply_upmix_71(IXAudio2SourceVoice* source, IXAudio2MasteringVoice* master, uint32_t channels) {
    const std::string want = config_get_str("audio", "upmix", "off");
    if (want != "7.1") return false;
    if (channels != 6) {
        NXLOG_I("audio", "xaudio2: [audio] upmix = 7.1 needs the game's 5.1 mix ([audio] channels = 6); playing %u channels as they are",
                channels);
        return false;
    }
    DWORD mask = 0;
    XAUDIO2_VOICE_DETAILS details{};
    master->GetVoiceDetails(&details);
    if (FAILED(master->GetChannelMask(&mask)) || mask != kChannelMask71 || details.InputChannels != 8) {
        NXLOG_I("audio", "xaudio2: [audio] upmix = 7.1: the device is not 7.1 (mask 0x%lx, %u channels); left to Windows",
                static_cast<unsigned long>(mask), details.InputChannels);
        return false;
    }
    // Rows: device channels in mask order (FL FR FC LFE BL BR SL SR); columns: the 5.1 source (FL FR FC LFE BL BR).
    constexpr float g = 0.70710678f;
    float m[8 * 6] = {};
    for (int c = 0; c < 4; c++) m[c * 6 + c] = 1.0f;
    m[4 * 6 + 4] = g, m[6 * 6 + 4] = g;  // back left -> back left + side left
    m[5 * 6 + 5] = g, m[7 * 6 + 5] = g;  // back right -> back right + side right
    const HRESULT hr = source->SetOutputMatrix(master, 6, 8, m);
    if (FAILED(hr)) {
        NXLOG_W("audio", "xaudio2: [audio] upmix = 7.1: SetOutputMatrix failed (0x%08lx); left to Windows", static_cast<unsigned long>(hr));
        return false;
    }
    NXLOG_I("audio", "xaudio2: 7.1 upmix on (5.1 surrounds spread over the side and back speakers)");
    return true;
}

std::string to_utf8(const std::wstring& w) {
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

void log_devices(const std::vector<OutputDevice>& devices) {
    if (devices.empty()) NXLOG_I("audio", "xaudio2: no active output endpoints");
    for (const OutputDevice& d : devices) {
        NXLOG_I("audio", "xaudio2: output device%s: %s [%s]", d.is_default ? " (default)" : "", d.name.c_str(),
                to_utf8(d.id).c_str());
    }
}

// The endpoint [audio] device asks for. "default" (or empty) is the default endpoint (empty id). Otherwise an exact endpoint id
// wins, then the first endpoint whose friendly name contains the text (ASCII case-insensitive). No match: a warning and the default.
std::wstring pick_device(const std::vector<OutputDevice>& devices, const std::string& want) {
    if (want.empty() || lower_ascii(want) == "default") return {};
    for (const OutputDevice& d : devices) {
        if (to_utf8(d.id) == want) return d.id;
    }
    const std::string needle = lower_ascii(want);
    for (const OutputDevice& d : devices) {
        if (lower_ascii(d.name).find(needle) != std::string::npos) return d.id;
    }
    NXLOG_W("audio", "xaudio2: [audio] device = %s matches no active output device; using the default device", want.c_str());
    return {};
}

class XAudio2Sink final : public AudioSink {
public:
    ~XAudio2Sink() override { close(); }

    bool open(uint32_t sample_rate, uint32_t channels) override;
    void close() override;
    uint32_t write(const int16_t* pcm, uint32_t frames) override;
    uint32_t queued_frames() override;
    bool has_device_clock() const override { return true; }   // SamplesPlayed is the device's own clock
    bool device_playing() override;                           // a voice is open and the engine reported no lost device
    const char* name() const override { return "xaudio2"; }
    SinkStats stats() override;

private:
    struct Slot {
        std::vector<int16_t> pcm;   // kSlotFrames * channels values
        uint32_t frames = 0;
        bool busy = false;          // submitted and not yet finished by the voice
    };

    // The voice callback. XAudio2 calls it on its own thread. OnBufferEnd returns a buffer to the pool; OnVoiceProcessingPassStart
    // checks for underruns.
    struct Callback final : IXAudio2VoiceCallback {
        XAudio2Sink* owner = nullptr;
        void STDMETHODCALLTYPE OnVoiceProcessingPassStart(UINT32 bytes_required) noexcept override {
            owner->on_pass_start(bytes_required);
        }
        void STDMETHODCALLTYPE OnVoiceProcessingPassEnd() noexcept override {}
        void STDMETHODCALLTYPE OnStreamEnd() noexcept override {}
        void STDMETHODCALLTYPE OnBufferStart(void*) noexcept override {}
        void STDMETHODCALLTYPE OnBufferEnd(void* ctx) noexcept override {
            const uint32_t idx = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(ctx));
            if (idx == kTailCtx) owner->tail_busy_.store(false);
            else owner->release_slot(idx);
        }
        void STDMETHODCALLTYPE OnLoopEnd(void*) noexcept override {}
        void STDMETHODCALLTYPE OnVoiceError(void*, HRESULT error) noexcept override {
            NXLOG_W("audio", "xaudio2: voice error 0x%08lx", static_cast<unsigned long>(error));
        }
    };

    // The engine callback: OnCriticalError is how XAudio2 reports that the endpoint is gone (XAUDIO2_E_DEVICE_INVALIDATED and the like).
    struct EngineCallback final : IXAudio2EngineCallback {
        XAudio2Sink* owner = nullptr;
        void STDMETHODCALLTYPE OnProcessingPassStart() noexcept override {}
        void STDMETHODCALLTYPE OnProcessingPassEnd() noexcept override {}
        void STDMETHODCALLTYPE OnCriticalError(HRESULT error) noexcept override {
            if (!owner->lost_.exchange(true)) NXLOG_W("audio", "xaudio2: the output device was lost (0x%08lx)", static_cast<unsigned long>(error));
        }
    };

    void close_device();     // close() without forgetting the format, so the device can be opened again
    void follow_device();    // write thread, once a second: opens the device again when it was lost or the default endpoint moved
    void release_slot(uint32_t idx);
    void on_pass_start(UINT32 bytes_required) noexcept;
    void note_queued(uint32_t buffers) noexcept;
    uint32_t queued_now() noexcept;                  // submitted frames minus the frames the device has played
    void note_queue_frames(bool playing) noexcept;   // peak and low water marks of queued_now()
    uint32_t submit(const int16_t* pcm, uint32_t frames, bool boosted = false);   // boosted: the volume boost is already applied
    void teardown();   // destroys the voices and the engine and undoes our COM initialisation; safe when nothing is open

    IXAudio2* engine_ = nullptr;
    IXAudio2MasteringVoice* master_ = nullptr;
    IXAudio2SourceVoice* source_ = nullptr;
    Callback callback_;
    EngineCallback engine_callback_;
    std::atomic<bool> lost_{false};        // the engine reported a critical error since open()
    bool logged_no_devices_ = false;       // open() found no endpoint and said so (said again only after a device was seen)
    uint32_t want_rate_ = 0, want_channels_ = 0;   // the format the caller opened (0: closed by the caller)
    bool follow_default_ = false;          // opened on the default endpoint: follow it when it moves
    std::wstring opened_default_id_;       // the default endpoint when the device was opened
    std::string opened_want_;              // [audio] device when the device was opened: a menu that changes it reopens (follow_device)
    ULONGLONG next_device_check_ms_ = 0;
    bool com_owned_ = false;          // this sink called CoInitializeEx successfully and must balance it
    DWORD com_thread_ = 0;            // the thread that did, so CoUninitialize runs there
    uint32_t channels_ = 0;
    uint32_t rate_ = 48000;
    float applied_volume_ = 1.0f;     // the volume last set on the source voice (write thread)
    BoostLimiter boost_;               // volume above 1.0 (write thread)
    PostState post_;                   // audio_post state (write thread)

    std::mutex mu_;                   // guards slots_ (write, queued_frames and the callback)
    std::mutex voice_mu_;             // keeps source_ alive while queued_frames() reads it from another thread (the stats logger);
                                      // never taken on XAudio2's own thread, since DestroyVoice waits for the callbacks
    std::vector<Slot> slots_ = std::vector<Slot>(kSlots);

    // Counters for stats(). They are not reset by open().
    std::atomic<uint64_t> frames_written_{0};
    std::atomic<uint64_t> frames_accepted_{0};
    std::atomic<uint64_t> frames_dropped_{0};
    std::atomic<uint64_t> underruns_{0};
    std::atomic<uint32_t> queued_peak_{0};
    std::atomic<uint64_t> submitted_frames_{0};          // frames handed to the voice since open()
    std::atomic<uint32_t> queue_peak_frames_{0};
    std::atomic<uint32_t> queue_low_frames_{0xffffffffu};
    std::atomic<bool> started_{false};   // a buffer has been submitted since open()
    std::atomic<bool> starved_{false};   // the device is out of buffers now; an underrun is counted once per such stretch

    // [audio] gap_fades (audio_gap_fade.h): read at open(). write() keeps the last 2 ms back; when the voice runs dry, the callback
    // plays that tail faded to zero (from tail_pcm_, outside the pool), and what follows fades in. submit_mu_ orders the two submitters:
    // write() holds it while it submits, the callback only try-locks it (a write in progress means the voice is about to get data).
    static constexpr uint32_t kTailCtx = 0xFFFFu;
    bool fades_ = false;
    GapFade fade_;                       // under submit_mu_
    std::vector<int16_t> boosted_in_;    // write(): the new frames with the boost applied
    std::vector<int16_t> staged_;        // write(): the frames to submit now
    std::vector<int16_t> tail_pcm_;      // the faded tail while the voice plays it
    std::atomic<bool> tail_busy_{false};
    std::mutex submit_mu_;
    std::atomic<uint64_t> gap_fades_{0}; // tails faded into a gap (logged from write() and at close)
    uint64_t gap_fades_logged_ = 0;      // write() thread
    ULONGLONG next_fade_log_ms_ = 0;
};

bool XAudio2Sink::open(uint32_t sample_rate, uint32_t channels) {
    // The start-up probe (audio_sink.cpp) leaves the device open; the first real open at the same format, before any frame was
    // written, keeps it instead of closing and opening it again (two opens at start can be heard as a click). Later opens (device
    // follow, a reopen by audren/audout) close and open as always.
    if (source_ && !lost_.load() && frames_written_.load() == 0 && sample_rate == rate_ && channels == channels_ &&
        config_get_str("audio", "device", "default") == opened_want_ && !(follow_default_ && default_output_id() != opened_default_id_)) {
        return true;   // (a default endpoint that moved since the probe is opened again here, not a second later by follow_device)
    }
    close_device();
    if (channels != 2 && channels != 6) {
        NXLOG_W("audio", "xaudio2: %u channels not supported (2 or 6)", channels);
        return false;
    }
    if (sample_rate < XAUDIO2_MIN_SAMPLE_RATE || sample_rate > XAUDIO2_MAX_SAMPLE_RATE) {
        NXLOG_W("audio", "xaudio2: sample rate %u out of range", sample_rate);
        return false;
    }

    // XAudio2 wants COM. Initialise it only when this thread has no mode yet; an existing mode (RPC_E_CHANGED_MODE) is kept.
    const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (com == S_OK || com == S_FALSE) {
        com_owned_ = true;
        com_thread_ = GetCurrentThreadId();
    } else if (com != RPC_E_CHANGED_MODE) {
        NXLOG_W("audio", "xaudio2: CoInitializeEx failed (0x%08lx)", static_cast<unsigned long>(com));
        return false;
    }

    want_rate_ = sample_rate;
    want_channels_ = channels;
    lost_.store(false);
    // No active endpoint at all (nothing plugged in): fail before creating an engine, logging it once until a device shows up, since
    // the caller tries again (follow_device once a second, the renderer's device every second; audio_sink.cpp keeps this sink at start).
    const std::vector<OutputDevice> devices = list_output_devices();
    if (devices.empty() && default_output_id().empty()) {   // (an enumeration error alone still tries the default device below)
        if (!logged_no_devices_) NXLOG_W("audio", "xaudio2: no active output endpoints; looking again every second");
        logged_no_devices_ = true;
        teardown();
        return false;
    }
    logged_no_devices_ = false;
    HRESULT hr = XAudio2Create(&engine_, 0, XAUDIO2_DEFAULT_PROCESSOR);
    if (FAILED(hr)) {
        NXLOG_W("audio", "xaudio2: XAudio2Create failed (0x%08lx)", static_cast<unsigned long>(hr));
        teardown();
        return false;
    }

    engine_callback_.owner = this;
    engine_->RegisterForCallbacks(&engine_callback_);
    log_devices(devices);
    opened_want_ = config_get_str("audio", "device", "default");
    const std::wstring device_id = pick_device(devices, opened_want_);
    follow_default_ = device_id.empty();
    opened_default_id_.clear();
    for (const OutputDevice& d : devices)
        if (d.is_default) opened_default_id_ = d.id;
    auto create_master = [this](const wchar_t* id) {
        return engine_->CreateMasteringVoice(&master_, XAUDIO2_DEFAULT_CHANNELS, XAUDIO2_DEFAULT_SAMPLERATE, 0, id, nullptr,
                                             AudioCategory_GameEffects);
    };
    bool fell_back = false;   // the chosen device failed: the default plays
    hr = create_master(device_id.empty() ? nullptr : device_id.c_str());
    if (FAILED(hr) && !device_id.empty()) {
        NXLOG_W("audio", "xaudio2: the chosen output device failed (CreateMasteringVoice 0x%08lx); using the default device",
                static_cast<unsigned long>(hr));
        hr = create_master(nullptr);
        fell_back = true;
    }
    if (FAILED(hr)) {
        NXLOG_W("audio", "xaudio2: no audio output device (CreateMasteringVoice 0x%08lx)", static_cast<unsigned long>(hr));
        teardown();
        return false;
    }

    // Stereo is plain PCM; 5.1 needs WAVEFORMATEXTENSIBLE with the channel mask.
    WAVEFORMATEXTENSIBLE wfx{};
    WAVEFORMATEX& f = wfx.Format;
    f.wFormatTag = channels == 2 ? WAVE_FORMAT_PCM : WAVE_FORMAT_EXTENSIBLE;
    f.nChannels = static_cast<WORD>(channels);
    f.nSamplesPerSec = sample_rate;
    f.wBitsPerSample = 16;
    f.nBlockAlign = static_cast<WORD>(channels * 2);
    f.nAvgBytesPerSec = sample_rate * f.nBlockAlign;
    if (channels == 6) {
        f.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
        wfx.Samples.wValidBitsPerSample = 16;
        wfx.dwChannelMask = kChannelMask51;
        wfx.SubFormat = kSubtypePcm;
    }

    {  // before the voice exists: its callback reads fades_
        std::lock_guard<std::mutex> sl(submit_mu_);
        fades_ = config_get_bool("audio", "gap_fades", false);
        fade_.reset(channels);
        tail_busy_.store(false);
        if (fades_) NXLOG_I("audio", "xaudio2: gap fades on (2 ms held back; fade out into a gap, fade in after it)");
    }
    started_.store(false);
    starved_.store(false);
    submitted_frames_.store(0);
    callback_.owner = this;
    hr = engine_->CreateSourceVoice(&source_, &wfx.Format, 0, XAUDIO2_DEFAULT_FREQ_RATIO, &callback_, nullptr, nullptr);
    if (FAILED(hr)) {
        NXLOG_W("audio", "xaudio2: CreateSourceVoice(%u Hz, %u ch) failed (0x%08lx)", sample_rate, channels,
                static_cast<unsigned long>(hr));
        teardown();
        return false;
    }
    hr = source_->Start(0);
    if (FAILED(hr)) {
        NXLOG_W("audio", "xaudio2: source voice Start failed (0x%08lx)", static_cast<unsigned long>(hr));
        teardown();
        return false;
    }
    const bool upmixed = apply_upmix_71(source_, master_, channels);
    applied_volume_ = std::min(effective_volume(), 1.0f);
    source_->SetVolume(applied_volume_);
    boost_ = BoostLimiter{};
    post_ = PostState{};
    set_output_roles(roles_for(channels), channels);

    // What plays, for Recomp Options and the overlay; and a warning when Windows mixes the device at another rate than the game's
    // (44.1 kHz is common): Windows then resamples everything the game plays.
    XAUDIO2_VOICE_DETAILS mdetails{};
    master_->GetVoiceDetails(&mdetails);
    std::string dev_name;
    for (const OutputDevice& d : devices)
        if ((device_id.empty() || fell_back) ? d.is_default : d.id == device_id) dev_name = d.name;
    char status[160];
    std::snprintf(status, sizeof status, "XAudio2, %s%s, %s", channels == 6 ? "5.1" : "stereo", upmixed ? " to 7.1" : "",
                  dev_name.empty() ? "default device" : dev_name.c_str());
    set_output_status(status);
    if (mdetails.InputSampleRate != sample_rate) {
        NXLOG_W("audio", "xaudio2: Windows mixes this device at %u Hz, the game plays %u Hz: Windows resamples it. Set the device to %u Hz "
                "in Windows Sound settings (device Properties > Advanced) for the cleanest sound", mdetails.InputSampleRate, sample_rate,
                sample_rate);
        char rate_note[200];
        std::snprintf(rate_note, sizeof rate_note, "%s (device at %.1f kHz)", status, mdetails.InputSampleRate / 1000.0);
        set_output_status(rate_note);
    }

    {
        std::lock_guard<std::mutex> lk(mu_);
        for (Slot& s : slots_) {
            s.pcm.assign(static_cast<size_t>(kSlotFrames) * channels, 0);
            s.frames = 0;
            s.busy = false;
        }
    }
    channels_ = channels;
    rate_ = sample_rate;
    NXLOG_I("audio", "xaudio2: opened %u Hz, %u channels, volume %.2f", sample_rate, channels, effective_volume());
    return true;
}

void XAudio2Sink::close() {
    want_rate_ = want_channels_ = 0;
    close_device();
}

void XAudio2Sink::follow_device() {
    if (!want_rate_) return;
    const ULONGLONG now = GetTickCount64();
    if (now < next_device_check_ms_) return;
    next_device_check_ms_ = now + 1000;
    const bool lost = lost_.load(std::memory_order_relaxed) || !source_;   // !source_: an earlier attempt found no device
    const bool chosen = config_get_str("audio", "device", "default") != opened_want_;   // a menu picked another device ([audio] device)
    if (!lost && !chosen && !follow_default_) return;
    const std::wstring def = default_output_id();
    if (def.empty()) return;                                               // no output device at all: look again in a second
    if (!lost && !chosen && def == opened_default_id_) return;
    NXLOG_I("audio", "xaudio2: %s: opening the output device again",
            lost ? "the output device was lost" : chosen ? "another output device was chosen" : "the default output device changed");
    open(want_rate_, want_channels_);
}

void XAudio2Sink::close_device() {
    if (!engine_ && !com_owned_) return;
    if (source_) {
        NXLOG_I("audio", "%s", format_stats(name(), stats()).c_str());
        if (fades_) {
            NXLOG_I("audio", "xaudio2: gap fades: %llu gaps faded out", static_cast<unsigned long long>(gap_fades_.load()));
            std::lock_guard<std::mutex> sl(submit_mu_);
            frames_dropped_.fetch_add(fade_.held_frames(), std::memory_order_relaxed);  // the held 2 ms never play
            fade_.reset(channels_);
        }
        started_.store(false);
        source_->Stop(0);
        source_->FlushSourceBuffers();
        // DestroyVoice waits for the audio thread to leave the callbacks.
        std::lock_guard<std::mutex> vl(voice_mu_);
        source_->DestroyVoice();
        source_ = nullptr;
    }
    teardown();
    std::lock_guard<std::mutex> lk(mu_);
    for (Slot& s : slots_) {
        s.frames = 0;
        s.busy = false;
    }
}

void XAudio2Sink::teardown() {
    if (source_) {   // open_device failing after CreateSourceVoice: the voice would outlive its engine and be used by submit/stats
        std::lock_guard<std::mutex> vl(voice_mu_);
        source_->DestroyVoice();
        source_ = nullptr;
    }
    if (master_) {
        master_->DestroyVoice();
        master_ = nullptr;
    }
    if (engine_) {
        engine_->UnregisterForCallbacks(&engine_callback_);
        engine_->Release();
        engine_ = nullptr;
    }
    if (com_owned_) {
        com_owned_ = false;
        if (GetCurrentThreadId() == com_thread_) CoUninitialize();
    }
    channels_ = 0;
}

uint32_t XAudio2Sink::write(const int16_t* pcm, uint32_t frames) {
    follow_device();
    uint32_t accepted = 0;
    if (fades_ && pcm && frames) {
        // The count is logged when it changed, at most every 10 s (a close isn't reached when the game exits).
        const uint64_t faded = gap_fades_.load(std::memory_order_relaxed);
        const ULONGLONG now = GetTickCount64();
        if (faded != gap_fades_logged_ && now >= next_fade_log_ms_) {
            gap_fades_logged_ = faded;
            next_fade_log_ms_ = now + 10000;
            NXLOG_I("audio", "xaudio2: gap fades: %llu gaps faded out so far", static_cast<unsigned long long>(faded));
        }
        std::lock_guard<std::mutex> sl(submit_mu_);
        // The boost goes on before the hold, so the tail the callback plays into a gap has it too.
        boosted_in_.assign(pcm, pcm + static_cast<size_t>(frames) * channels_);
        {
            std::lock_guard<std::mutex> lk(mu_);
            apply_boost(boosted_in_.data(), frames, channels_, effective_volume(), rate_, boost_);
        }
        if (mono()) apply_mono(boosted_in_.data(), frames, channels_);   // before the hold, so a faded tail is mono too
        apply_post_s16(boosted_in_.data(), frames, channels_, rate_, post_);   // [audio] night_mode, balance, levels... (live; off: untouched)
        const uint32_t ready = fade_.push(boosted_in_.data(), frames, staged_);
        const uint32_t sent = ready ? submit(staged_.data(), ready, true) : 0;
        accepted = frames - std::min(frames, ready - sent);  // what didn't fit in the voice counts as dropped
    } else if (pcm && frames) {
        accepted = submit(pcm, frames);
    }
    frames_written_.fetch_add(frames, std::memory_order_relaxed);
    frames_accepted_.fetch_add(accepted, std::memory_order_relaxed);
    frames_dropped_.fetch_add(frames - accepted, std::memory_order_relaxed);
    return accepted;
}

uint32_t XAudio2Sink::submit(const int16_t* pcm, uint32_t frames, bool boosted) {
    if (!source_) return 0;
    const float boost = effective_volume();   // > 1: the software part of the volume, below
    const float volume = std::min(boost, 1.0f);
    if (volume != applied_volume_) {
        source_->SetVolume(volume);
        applied_volume_ = volume;
    }
    const size_t ch = channels_;
    uint32_t accepted = 0;
    while (accepted < frames) {
        XAUDIO2_VOICE_STATE state{};
        source_->GetState(&state);
        if (state.BuffersQueued >= kMaxQueued) break;

        const uint32_t n = std::min<uint32_t>(frames - accepted, kSlotFrames);
        uint32_t idx = kSlots;
        {
            std::lock_guard<std::mutex> lk(mu_);
            for (uint32_t i = 0; i < kSlots; i++) {
                if (!slots_[i].busy) {
                    idx = i;
                    break;
                }
            }
            if (idx == kSlots) break;   // pool empty: the voice has not returned buffers yet
            Slot& s = slots_[idx];
            s.busy = true;
            s.frames = n;
            std::memcpy(s.pcm.data(), pcm + static_cast<size_t>(accepted) * ch, static_cast<size_t>(n) * ch * sizeof(int16_t));
            if (!boosted) apply_boost(s.pcm.data(), n, static_cast<uint32_t>(ch), boost, rate_, boost_);
            if (!boosted && mono()) apply_mono(s.pcm.data(), n, static_cast<uint32_t>(ch));   // [audio] mono (live); write() did it on the fade path
            if (!boosted) apply_post_s16(s.pcm.data(), n, static_cast<uint32_t>(ch), rate_, post_);   // after mono: balance and the speaker test stay
        }

        XAUDIO2_BUFFER buf{};
        buf.AudioBytes = n * static_cast<UINT32>(ch) * 2;
        buf.pAudioData = reinterpret_cast<const BYTE*>(slots_[idx].pcm.data());
        buf.pContext = reinterpret_cast<void*>(static_cast<uintptr_t>(idx));
        const HRESULT hr = source_->SubmitSourceBuffer(&buf);
        if (FAILED(hr)) {
            release_slot(idx);
            break;
        }
        started_.store(true);
        starved_.store(false);
        submitted_frames_.fetch_add(n, std::memory_order_relaxed);
        note_queued(state.BuffersQueued + 1);
        note_queue_frames(false);
        accepted += n;
    }
    return accepted;
}

// Runs on XAudio2's audio thread. Cheap: one GetState and a few atomic updates.
void XAudio2Sink::on_pass_start(UINT32 bytes_required) noexcept {
    if (bytes_required == 0 || !started_.load() || !source_) return;
    XAUDIO2_VOICE_STATE state{};
    source_->GetState(&state);
    note_queued(state.BuffersQueued);
    note_queue_frames(true);
    const UINT32 queued_before = state.BuffersQueued;  // underruns are counted on this, as with fades off
    // bytes_required > 0 means this pass will run out of queued audio: with fades, the held tail goes in now, so it plays right after
    // the last buffer (a buffer submitted in this callback is used by this pass) and the gap starts with it fading to zero.
    if (fades_ && !tail_busy_.load() && submit_mu_.try_lock()) {
        {
            const uint32_t n = fade_.drain_faded(tail_pcm_);
            if (n > 0) {
                XAUDIO2_BUFFER buf{};
                buf.AudioBytes = n * static_cast<UINT32>(channels_) * 2;
                buf.pAudioData = reinterpret_cast<const BYTE*>(tail_pcm_.data());
                buf.pContext = reinterpret_cast<void*>(static_cast<uintptr_t>(kTailCtx));
                tail_busy_.store(true);
                if (FAILED(source_->SubmitSourceBuffer(&buf))) tail_busy_.store(false);
                else gap_fades_.fetch_add(1, std::memory_order_relaxed), submitted_frames_.fetch_add(n, std::memory_order_relaxed);
            }
        }
        submit_mu_.unlock();
    }
    if (queued_before == 0) {
        if (!starved_.exchange(true)) underruns_.fetch_add(1, std::memory_order_relaxed);
    } else if (!(fades_ && tail_busy_.load() && queued_before == 1)) {  // the faded tail alone doesn't end the gap
        starved_.store(false);
    }
}

void XAudio2Sink::note_queued(uint32_t buffers) noexcept {
    uint32_t peak = queued_peak_.load(std::memory_order_relaxed);
    while (buffers > peak && !queued_peak_.compare_exchange_weak(peak, buffers, std::memory_order_relaxed)) {
    }
}

// The device's play position is SamplesPlayed of the source voice: it counts the samples the voice has consumed, so submitted minus played
// is exact (not rounded to whole buffers). A voice that starved keeps counting only what it really played.
uint32_t XAudio2Sink::queued_now() noexcept {
    IXAudio2SourceVoice* v = source_;
    if (!v) return 0;
    XAUDIO2_VOICE_STATE state{};
    v->GetState(&state);
    const uint64_t submitted = submitted_frames_.load(std::memory_order_relaxed);
    return submitted > state.SamplesPlayed ? static_cast<uint32_t>(submitted - state.SamplesPlayed) : 0u;
}

void XAudio2Sink::note_queue_frames(bool playing) noexcept {
    const uint32_t q = queued_now();
    uint32_t peak = queue_peak_frames_.load(std::memory_order_relaxed);
    while (q > peak && !queue_peak_frames_.compare_exchange_weak(peak, q, std::memory_order_relaxed)) {
    }
    if (playing && q > 0 && submitted_frames_.load(std::memory_order_relaxed) > rate_ / 2 + q) {   // not the start-up fill: after half a second played
        uint32_t low = queue_low_frames_.load(std::memory_order_relaxed);
        while (q < low && !queue_low_frames_.compare_exchange_weak(low, q, std::memory_order_relaxed)) {
        }
    }
}

bool XAudio2Sink::device_playing() {
    if (lost_.load(std::memory_order_relaxed)) return false;
    std::lock_guard<std::mutex> vl(voice_mu_);
    return source_ != nullptr;
}

uint32_t XAudio2Sink::queued_frames() {
    {
        std::lock_guard<std::mutex> vl(voice_mu_);
        if (source_) return queued_now();
    }
    std::lock_guard<std::mutex> lk(mu_);
    uint32_t total = 0;
    for (const Slot& s : slots_) {
        if (s.busy) total += s.frames;
    }
    return total;
}

SinkStats XAudio2Sink::stats() {
    SinkStats s;
    s.frames_written = frames_written_.load(std::memory_order_relaxed);
    s.frames_accepted = frames_accepted_.load(std::memory_order_relaxed);
    s.frames_dropped = frames_dropped_.load(std::memory_order_relaxed);
    s.underruns = underruns_.load(std::memory_order_relaxed);
    s.queued_peak = queued_peak_.load(std::memory_order_relaxed);
    s.queued_peak_frames = queue_peak_frames_.load(std::memory_order_relaxed);
    const uint32_t low = queue_low_frames_.load(std::memory_order_relaxed);
    s.queued_low_frames = low == 0xffffffffu ? 0 : low;
    s.sample_rate = rate_;
    return s;
}

void XAudio2Sink::release_slot(uint32_t idx) {
    std::lock_guard<std::mutex> lk(mu_);
    if (idx >= kSlots) return;
    slots_[idx].busy = false;
    slots_[idx].frames = 0;
}

}  // namespace

std::shared_ptr<AudioSink> make_xaudio2_sink() {
    // The sink is only useful when the system XAudio2 DLL is there; the device is opened later in open().
    HMODULE lib = LoadLibraryExW(L"xaudio2_9.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!lib) return nullptr;
    FreeLibrary(lib);
    return std::make_shared<XAudio2Sink>();
}

}  // namespace nxrt::audio
