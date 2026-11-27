// SPDX-License-Identifier: GPL-3.0-or-later
// Scheduling for the audio renderer's two threads (the DSP thread and the thread that paces it). Not in the Ryujinx port. The renderer has
// to deliver a 5 ms frame every 5 ms while the game's render and loading threads keep every core busy; a frame that comes late is a click
// on the sound card. The threads join the Multimedia Class Scheduler Service task "Pro Audio" (the Windows way for an audio thread to get
// the CPU on time) and the system timer runs at 1 ms while the renderer is up, so the pacing sleeps are not rounded up to 15 ms.
// Linux: no MMCSS. BoostAudioThread lowers the nice value of the calling thread (best effort: an unprivileged process may only raise it
// within RLIMIT_NICE, and the call then changes nothing); ScopedAudioLockBoost does nothing (a nice change per lock hold costs two
// syscalls and normally cannot be undone without privilege); the timer resolution is the os layer's no-op (clock_nanosleep is precise).
#pragma once
#ifdef _WIN32
#include <windows.h>
#include <avrt.h>
#include <mmsystem.h>
#else
#include <sys/resource.h>
#include <time.h>

#include "nxrt/os/thread.h"
#include "nxrt/os/time.h"
#endif

#include <atomic>
#include <cstdint>
#include <cstdio>

#include "nxrt/log.h"

#ifdef _WIN32
#pragma comment(lib, "avrt.lib")
#pragma comment(lib, "winmm.lib")
#endif

namespace nxrt::audren {

// Call at the top of an audio thread. The handle is released when the thread ends (the OS drops the registration then).
// `name` goes in the one log line that says which way it went (our addition: the 4-core laptop runs of Dec 7 left open whether the
// audio threads got the MMCSS boost).
inline void BoostAudioThread(const char* name = "audio") {
#ifdef _WIN32
    DWORD task = 0;
    HANDLE mm = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task);
    if (mm != nullptr) {
        const BOOL high = AvSetMmThreadPriority(mm, AVRT_PRIORITY_HIGH);
        NXLOG_I("AudioRenderer", "%s thread: MMCSS Pro Audio (task %lu)%s, thread priority now %d", name, static_cast<unsigned long>(task),
                high ? "" : ", AvSetMmThreadPriority failed", GetThreadPriority(GetCurrentThread()));
    } else {
        const DWORD err = GetLastError();
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
        NXLOG_W("AudioRenderer", "%s thread: MMCSS refused (error %lu), THREAD_PRIORITY_HIGHEST instead, thread priority now %d", name,
                static_cast<unsigned long>(err), GetThreadPriority(GetCurrentThread()));
    }
#else
    const bool raised = nxrt::os::thread_set_priority(nxrt::os::Priority::Highest);   // false without privilege: the thread keeps its priority
    NXLOG_I("AudioRenderer", "%s thread: %s", name, raised ? "priority raised (nice)" : "priority unchanged (no privilege to lower the nice value)");
#endif
}

// CPU time (user + kernel) the calling thread has used, in ns; 0 if the system won't say. A slow frame with little CPU time in it was
// spent waiting or descheduled, not computing.
inline int64_t ThreadCpuNs() {
#ifdef _WIN32
    FILETIME created{}, exited{}, kernelTime{}, userTime{};
    if (!GetThreadTimes(GetCurrentThread(), &created, &exited, &kernelTime, &userTime)) return 0;
    auto ns = [](const FILETIME& f) { return static_cast<int64_t>(((static_cast<uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime) * 100); };
    return ns(kernelTime) + ns(userTime);
#else
    timespec ts{};
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) != 0) return 0;
    return static_cast<int64_t>(ts.tv_sec) * 1000000000 + ts.tv_nsec;
#endif
}

// Raises the calling thread's priority for the lifetime of the object and restores it afterwards. Used by the thread that updates the
// renderer while it holds the renderer's lock (a stand-in for priority inheritance).
#ifndef _WIN32
class ScopedAudioLockBoost {
  public:
    ScopedAudioLockBoost() noexcept {}   // user-provided, so an unused local of this type is not a warning
    ScopedAudioLockBoost(const ScopedAudioLockBoost&) = delete;
    ScopedAudioLockBoost& operator=(const ScopedAudioLockBoost&) = delete;
};
#else
class ScopedAudioLockBoost {
  public:
    ScopedAudioLockBoost() : _thread(GetCurrentThread()), _old(GetThreadPriority(_thread)) {
        if (_old != THREAD_PRIORITY_ERROR_RETURN && _old < THREAD_PRIORITY_HIGHEST) {
            _changed = SetThreadPriority(_thread, THREAD_PRIORITY_HIGHEST) != 0;
        }
    }
    ~ScopedAudioLockBoost() {
        if (_changed) {
            SetThreadPriority(_thread, _old);
        }
    }
    ScopedAudioLockBoost(const ScopedAudioLockBoost&) = delete;
    ScopedAudioLockBoost& operator=(const ScopedAudioLockBoost&) = delete;

  private:
    HANDLE _thread;
    int _old;
    bool _changed = false;
};
#endif

// Holds the 1 ms timer resolution for as long as any renderer runs (reference counted).
// Our addition (not in Ryujinx): a log line with the CPU time an audio thread has used so far (user + kernel), so the [audio] thread
// modes can be compared. Written every 12,000 frames (about a minute) and when the thread ends: a game closed by killing the process
// never ends its audio threads. `start` is the thread's start on the steady clock, in ns.
// `emit`: who writes the line (our audio thread hands it to its log helper, audio_native/audio_log.h); null: the game log, here.
using AudioLogEmit = void (*)(::nxrt::LogLevel level, const char* tag, const char* site, const char* text);
inline void LogAudioThreadCpu(const char* name, int64_t startNs, int64_t endNs, uint64_t frames, AudioLogEmit emit = nullptr) {
#ifdef _WIN32
    FILETIME created{}, exited{}, kernelTime{}, userTime{};
    if (!GetThreadTimes(GetCurrentThread(), &created, &exited, &kernelTime, &userTime)) return;
    auto ms = [](const FILETIME& f) { return static_cast<double>((static_cast<uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime) / 1e4; };
#else
    rusage ru{};   // RUSAGE_THREAD: the calling thread's user and system time
    if (getrusage(RUSAGE_THREAD, &ru) != 0) return;
    const timeval userTime = ru.ru_utime, kernelTime = ru.ru_stime;
    auto ms = [](const timeval& t) { return static_cast<double>(t.tv_sec) * 1e3 + static_cast<double>(t.tv_usec) / 1e3; };
#endif
    const double cpuMs = ms(kernelTime) + ms(userTime), wallMs = static_cast<double>(endNs - startNs) / 1e6;
    static constexpr const char* kFmt = "audio thread cpu: %s used %.0f ms (user %.0f, kernel %.0f) in %.1f s, %.2f%% of a core, %llu frames, %.1f us a frame";
    char text[512];
    std::snprintf(text, sizeof text, kFmt, name, cpuMs, ms(userTime), ms(kernelTime), wallMs / 1e3, wallMs > 0 ? 100.0 * cpuMs / wallMs : 0.0,
                  static_cast<unsigned long long>(frames), frames ? 1e3 * cpuMs / static_cast<double>(frames) : 0.0);
    if (emit != nullptr) {
        emit(::nxrt::LogLevel::Info, "AudioRenderer", kFmt, text);
    } else {
        ::nxrt::log_text(::nxrt::LogLevel::Info, "AudioRenderer", kFmt, text);
    }
}

class TimerResolutionScope {
  public:
    static void Acquire() {
        if (_count.fetch_add(1) == 0) {
#ifdef _WIN32
            timeBeginPeriod(1);
#else
            nxrt::os::timer_resolution_begin(1);
#endif
        }
    }
    static void Release() {
        if (_count.fetch_sub(1) == 1) {
#ifdef _WIN32
            timeEndPeriod(1);
#else
            nxrt::os::timer_resolution_end(1);
#endif
        }
    }

  private:
    static inline std::atomic<int> _count{0};
};

}  // namespace nxrt::audren
