// SPDX-License-Identifier: GPL-3.0-or-later
// Inline lock and condition variable types for the runtime's hot paths (the kernel lock, guest sync objects, write tracking). Windows: an
// SRWLOCK and a CONDITION_VARIABLE with the Win32 calls inline, the same instructions as calling them directly (the MSVC STL's std::mutex
// and std::condition_variable go through out-of-line _Mtx_* calls that also keep owner and count fields). Linux: std::mutex,
// std::shared_mutex and std::condition_variable (pthreads under libc++). Mutex and SharedMutex meet BasicLockable / Lockable, so
// std::lock_guard, std::unique_lock and std::shared_lock work with them. Not in os.h: on Windows this header includes <windows.h>, so only
// files that used SRWLOCK directly include it.
#pragma once
#include <cstdint>
#include <mutex>          // std::lock_guard / std::unique_lock: users take these types with them
#include <shared_mutex>   // std::shared_lock (SharedMutex)

#ifdef _WIN32
#include <windows.h>
#else
#include <chrono>
#include <condition_variable>
#endif

namespace nxrt::os {

constexpr uint32_t kWaitForever = 0xFFFFFFFFu;   // Cond::wait_ms: no time limit (INFINITE)

#ifdef _WIN32

class Mutex {   // an exclusive SRWLOCK
public:
    constexpr Mutex() noexcept = default;
    Mutex(const Mutex&) = delete;
    Mutex& operator=(const Mutex&) = delete;
    void lock() noexcept { AcquireSRWLockExclusive(&l_); }
    bool try_lock() noexcept { return TryAcquireSRWLockExclusive(&l_) != 0; }
    void unlock() noexcept { ReleaseSRWLockExclusive(&l_); }
    SRWLOCK* native() noexcept { return &l_; }

private:
    SRWLOCK l_ = SRWLOCK_INIT;
};

class SharedMutex {   // an SRWLOCK taken exclusive or shared
public:
    constexpr SharedMutex() noexcept = default;
    SharedMutex(const SharedMutex&) = delete;
    SharedMutex& operator=(const SharedMutex&) = delete;
    void lock() noexcept { AcquireSRWLockExclusive(&l_); }
    bool try_lock() noexcept { return TryAcquireSRWLockExclusive(&l_) != 0; }
    void unlock() noexcept { ReleaseSRWLockExclusive(&l_); }
    void lock_shared() noexcept { AcquireSRWLockShared(&l_); }
    bool try_lock_shared() noexcept { return TryAcquireSRWLockShared(&l_) != 0; }
    void unlock_shared() noexcept { ReleaseSRWLockShared(&l_); }

private:
    SRWLOCK l_ = SRWLOCK_INIT;
};

// A CONDITION_VARIABLE (pointer sized, all zero when free: kernel_internal.h keeps one in KThread::cv_storage).
class Cond {
public:
    constexpr Cond() noexcept = default;
    Cond(const Cond&) = delete;
    Cond& operator=(const Cond&) = delete;
    // m is held; released while sleeping and held again on return. Spurious wakes happen: callers re-check their condition.
    void wait(Mutex& m) noexcept { SleepConditionVariableSRW(&c_, m.native(), INFINITE, 0); }
    // The same with a limit in ms (kWaitForever = none); false when it ran out.
    bool wait_ms(Mutex& m, uint32_t ms) noexcept { return SleepConditionVariableSRW(&c_, m.native(), ms, 0) != 0; }
    void notify_one() noexcept { WakeConditionVariable(&c_); }
    void notify_all() noexcept { WakeAllConditionVariable(&c_); }

private:
    CONDITION_VARIABLE c_ = CONDITION_VARIABLE_INIT;
};

#else

class Mutex {
public:
    Mutex() = default;
    Mutex(const Mutex&) = delete;
    Mutex& operator=(const Mutex&) = delete;
    void lock() { m_.lock(); }
    bool try_lock() noexcept { return m_.try_lock(); }
    void unlock() noexcept { m_.unlock(); }

private:
    friend class Cond;
    std::mutex m_;
};

class SharedMutex {
public:
    SharedMutex() = default;
    SharedMutex(const SharedMutex&) = delete;
    SharedMutex& operator=(const SharedMutex&) = delete;
    void lock() { m_.lock(); }
    bool try_lock() noexcept { return m_.try_lock(); }
    void unlock() noexcept { m_.unlock(); }
    void lock_shared() { m_.lock_shared(); }
    bool try_lock_shared() noexcept { return m_.try_lock_shared(); }
    void unlock_shared() noexcept { m_.unlock_shared(); }

private:
    std::shared_mutex m_;
};

class Cond {
public:
    Cond() = default;
    Cond(const Cond&) = delete;
    Cond& operator=(const Cond&) = delete;
    void wait(Mutex& m) {
        std::unique_lock<std::mutex> lk(m.m_, std::adopt_lock);   // held by the caller, and still held on return
        c_.wait(lk);
        lk.release();
    }
    bool wait_ms(Mutex& m, uint32_t ms) {
        if (ms == kWaitForever) {
            wait(m);
            return true;
        }
        std::unique_lock<std::mutex> lk(m.m_, std::adopt_lock);
        const bool signalled = c_.wait_for(lk, std::chrono::milliseconds(ms)) != std::cv_status::timeout;
        lk.release();
        return signalled;
    }
    void notify_one() noexcept { c_.notify_one(); }
    void notify_all() noexcept { c_.notify_all(); }

private:
    std::condition_variable c_;
};

#endif

}  // namespace nxrt::os
