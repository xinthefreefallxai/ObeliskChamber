// SPDX-License-Identifier: GPL-3.0-or-later
// Our audio renderer manager ([audio] renderer = native or shadow): hands out the session ids, opens one output device per session slot
// through the host driver (6 channels when it takes them, else stereo, at 48 kHz) and runs the sessions' frames on one audio thread
// (audio_thread.h): each 5 ms frame, every registered session builds its frame (the session's event is signalled then, as the port does
// when it queues a command list), renders it to its slot's device, and the thread waits until the devices need the next frame.
//
// The thread runs while at least one session is registered (from Open until Close), as the port's processor does. A frame holds the
// manager's slot lock from building to rendering, so Close waits for the frame in progress; the game's updates take only the session's
// own lock (session.h), so they wait for a frame's building, never for its rendering.
//
// Follows Ryujinx.Audio's AudioRendererManager and AudioProcessor (Ryujinx, MIT). Our code.
#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "../audren/Constants.h"
#include "../audren/Integration/IHardwareDevice.h"
#include "../audren/Integration/IHardwareDeviceDriver.h"
#include "../audren/Integration/IWritableEvent.h"
#include "../audren/Integration/ThreadBoost.h"
#include "audio_thread.h"
#include "session.h"
#include "nxrt/log.h"

namespace nxrt::audio_native {

// What the audio thread runs for a session slot: our session, or (shadow) our session and the port's side by side (port_shadow.h).
class Renderable {
  public:
    virtual ~Renderable() = default;
    // Builds the frame; false when the session is not active (nothing to render).
    virtual bool generate(ar::IHardwareDevice* device) = 0;
    // Renders the frame built last to the device.
    virtual void render(ar::IHardwareDevice* device) = 0;
};

// Our session as a Renderable.
class NativeRenderable : public Renderable {
  public:
    explicit NativeRenderable(Session& s) : s_(s) {}
    bool generate(ar::IHardwareDevice* device) override { return s_.generate(device); }
    void render(ar::IHardwareDevice* device) override { s_.render(device); }

  private:
    Session& s_;
};

class Manager {
  public:
    static constexpr size_t kSlots = static_cast<size_t>(ar::Constants::AudioRendererSessionCountMax);

    Manager() {
        for (size_t i = kSlots; i-- > 0;) free_ids_.push_back(static_cast<int32_t>(i));  // id 0 first, then the last released one (as the port)
    }
    Manager(const Manager&) = delete;
    Manager& operator=(const Manager&) = delete;
    ~Manager() {
        std::lock_guard<std::mutex> hold(start_lock_);
        stop_locked();
    }

    void Initialize(std::vector<ar::IWritableEvent*> events, ar::IHardwareDeviceDriver* driver) {
        events_ = std::move(events);
        driver_ = driver;
    }

    static uint64_t GetWorkBufferSize(const ar::AudioRendererConfiguration& c) { return Session::GetWorkBufferSize(c); }

    // The channel count of the devices the sessions render to (C# AudioProcessor.GetHardwareChannelCount): 6 when the driver supports
    // them, otherwise stereo (the device side down-mixes).
    uint32_t channel_count() const { return driver_ != nullptr && driver_->SupportsChannelCount(6) ? 6u : 2u; }

    // A session id, or -1 when every slot is taken.
    int32_t AcquireId() {
        std::lock_guard<std::mutex> hold(slot_lock_);
        if (free_ids_.empty()) return -1;
        const int32_t id = free_ids_.back();
        free_ids_.pop_back();
        return id;
    }
    void ReleaseId(int32_t id) {
        std::lock_guard<std::mutex> hold(slot_lock_);
        free_ids_.push_back(id);
    }
    ar::IWritableEvent* event(int32_t id) const { return static_cast<size_t>(id) < events_.size() ? events_[static_cast<size_t>(id)] : nullptr; }

    // C# OpenAudioRenderer: a new session of ours, registered (the thread starts with the first one).
    ar::ResultCode Open(std::unique_ptr<Session>& out, const ar::AudioRendererConfiguration& c, uint64_t work_buffer_size, uint64_t aruid) {
        out.reset();
        const int32_t id = AcquireId();
        if (id < 0) return ar::ResultCode::OperationFailed;  // the port asserts here (the SDK never opens more than its two sessions)
        auto s = std::make_unique<Session>(id, event(id));
        const ar::ResultCode r = s->Initialize(c, work_buffer_size, aruid);
        if (r != ar::ResultCode::Success) {
            ReleaseId(id);
            return r;
        }
        natives_[static_cast<size_t>(id)] = std::make_unique<NativeRenderable>(*s);
        Register(id, natives_[static_cast<size_t>(id)].get());
        out = std::move(s);
        return ar::ResultCode::Success;
    }
    // Before the session is destroyed: unregisters it (waiting for a frame in progress) and gives its id back.
    void Close(Session& s) {
        const int32_t id = s.GetSessionId();
        s.Disable();
        Unregister(id);
        natives_[static_cast<size_t>(id)].reset();
        ReleaseId(id);
    }

    // Register and Unregister hold start_lock_ throughout: the slot change, the "is any session left" decision and the thread's start or
    // stop are one step, so a Register can't come between an Unregister's decision and its stop (and be left without a thread).
    // Lock order: start_lock_, then slot_lock_ (the audio thread takes only slot_lock_, so stopping it under start_lock_ can't deadlock).
    void Register(int32_t id, Renderable* r) {
        std::lock_guard<std::mutex> start(start_lock_);
        {
            std::lock_guard<std::mutex> hold(slot_lock_);
            slots_[static_cast<size_t>(id)] = r;
        }
        if (!running_.load()) start_locked();
    }
    void Unregister(int32_t id) {
        std::lock_guard<std::mutex> start(start_lock_);
        bool any = false;
        {
            std::lock_guard<std::mutex> hold(slot_lock_);
            slots_[static_cast<size_t>(id)] = nullptr;
            for (Renderable* r : slots_) any = any || r != nullptr;
        }
        NXLOG_I("AudioRenderer", "Unregistered renderer (%d)", id);  // outside slot_lock_: the audio thread takes it every frame
        if (!any) stop_locked();
    }

  private:
    void start_locked() {
        devices_ = {};
        const uint32_t channels = channel_count();
        for (auto& d : devices_) d = driver_ != nullptr ? driver_->OpenHardwareDevice(static_cast<uint32_t>(ar::Constants::TargetSampleRate), channels) : nullptr;
        running_.store(true);
        thread_ = std::thread([this] { run(); });
    }
    void stop_locked() {
        if (!running_.load()) return;
        running_.store(false);
        thread_.join();
        devices_ = {};
        NXLOG_I("AudioRenderer", "Stopped audio renderer");
    }

    int64_t queued() {
        int64_t q = -1;
        for (auto& d : devices_)
            if (d != nullptr) q = std::max(q, d->GetQueuedNanoseconds());
        return q;
    }

    void run() {
        ar::BoostAudioThread("our audio");
        ar::TimerResolutionScope::Acquire();
        std::array<bool, kSlots> built{};
        std::unique_lock<std::mutex> frame;  // the slot lock, from building to rendering
        run_audio_thread(
            "our renderer", running_,
            [&] {
                frame = std::unique_lock<std::mutex>(slot_lock_);
                for (size_t i = 0; i < kSlots; i++) {
                    built[i] = slots_[i] != nullptr && slots_[i]->generate(devices_[i].get());
                    if (built[i] && event(static_cast<int32_t>(i)) != nullptr) event(static_cast<int32_t>(i))->Signal();
                }
            },
            [&] {
                const int64_t start = now_ns();
                for (size_t i = 0; i < kSlots; i++)
                    if (built[i] && slots_[i] != nullptr) slots_[i]->render(devices_[i].get());
                frame.unlock();
                return now_ns() - start;
            },
            [&] {
                // No session built a frame (all stopped, or none started yet): nothing goes to the devices, so their queue only drains
                // and the device-clock wait would never sleep. Pace by the host clock (one frame per 5 ms) until a session runs again.
                for (size_t i = 0; i < kSlots; i++)
                    if (built[i]) return queued();
                return int64_t{-1};
            });
        ar::TimerResolutionScope::Release();
    }

    std::vector<ar::IWritableEvent*> events_;
    ar::IHardwareDeviceDriver* driver_ = nullptr;
    std::mutex slot_lock_;   // slots_, free_ids_; held by the audio thread for each frame
    std::mutex start_lock_;  // Register / Unregister: the slots' changes with starting and stopping the thread (taken before slot_lock_)
    std::array<Renderable*, kSlots> slots_{};
    std::array<std::unique_ptr<NativeRenderable>, kSlots> natives_{};
    std::vector<int32_t> free_ids_;
    std::array<std::unique_ptr<ar::IHardwareDevice>, kSlots> devices_{};
    std::atomic<bool> running_{false};
    std::thread thread_;
};

}  // namespace nxrt::audio_native
