// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os threads on Windows: CreateThread with a stack *reservation* (STACK_SIZE_PARAM_IS_A_RESERVATION, as kernel/thread.cpp does),
// SetThreadPriority with the THREAD_PRIORITY_* levels, SetThreadDescription for names (looked up at run time: it is Windows 10 1607 and
// later, so a static import would raise the minimum Windows version), SuspendThread/GetThreadContext for samplers.
#include <windows.h>

#include <atomic>
#include <string>

#include "nxrt/os/thread.h"
#include "win_util.h"

namespace nxrt::os {

struct Thread {
    HANDLE h = nullptr;
    DWORD tid = 0;
    ThreadFn fn = nullptr;
    void* arg = nullptr;
    std::atomic<int> refs{2};   // the creator's handle and the running thread; the last one frees it
};
static void release(Thread* t) {
    if (t->refs.fetch_sub(1) == 1) delete t;
}

namespace {
// SetThreadDescription from kernel32, looked up once; null where Windows lacks it (threads then stay unnamed).
using SetThreadDescriptionFn = HRESULT(WINAPI*)(HANDLE, PCWSTR);
SetThreadDescriptionFn set_thread_description() {
    static const SetThreadDescriptionFn fn = [] {
        HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
        return k32 ? reinterpret_cast<SetThreadDescriptionFn>(reinterpret_cast<void*>(GetProcAddress(k32, "SetThreadDescription"))) : nullptr;
    }();
    return fn;
}
void describe(HANDLE h, const char* name) {
    if (SetThreadDescriptionFn fn = set_thread_description()) {
        std::wstring w = win::widen(name);
        fn(h, w.c_str());
    }
}
int win_priority(Priority p) {
    switch (p) {
        case Priority::Idle: return THREAD_PRIORITY_IDLE;
        case Priority::Lowest: return THREAD_PRIORITY_LOWEST;
        case Priority::BelowNormal: return THREAD_PRIORITY_BELOW_NORMAL;
        case Priority::Normal: return THREAD_PRIORITY_NORMAL;
        case Priority::AboveNormal: return THREAD_PRIORITY_ABOVE_NORMAL;
        case Priority::Highest: return THREAD_PRIORITY_HIGHEST;
        case Priority::TimeCritical: return THREAD_PRIORITY_TIME_CRITICAL;
    }
    return THREAD_PRIORITY_NORMAL;
}
thread_local unsigned long t_create_error = 0;   // GetLastError of this thread's last failed CreateThread
thread_local Thread* t_current = nullptr;   // the Thread this thread runs (null on threads thread_create did not make)

DWORD WINAPI thread_main(void* p) {
    Thread* t = static_cast<Thread*>(p);
    t_current = t;
    t->fn(t->arg);
    release(t);
    return 0;
}
}  // namespace

Thread* thread_create(const ThreadDesc& desc, ThreadFn fn, void* arg) {
    Thread* t = new Thread;
    t->fn = fn;
    t->arg = arg;
    DWORD flags = STACK_SIZE_PARAM_IS_A_RESERVATION | CREATE_SUSPENDED;
    t->h = CreateThread(nullptr, desc.stack_size, thread_main, t, flags, &t->tid);
    if (!t->h) {
        t_create_error = GetLastError();
        delete t;
        return nullptr;
    }
    if (desc.name) describe(t->h, desc.name);
    if (desc.priority != Priority::Normal) SetThreadPriority(t->h, win_priority(desc.priority));
    if (!desc.suspended) ResumeThread(t->h);
    return t;
}
unsigned long thread_create_error() { return t_create_error; }
void thread_start(Thread* t) { ResumeThread(t->h); }
void thread_join(Thread* t) {
    WaitForSingleObject(t->h, INFINITE);
    CloseHandle(t->h);
    release(t);
}
bool thread_wait_exit(Thread* t, uint32_t timeout_ms) { return WaitForSingleObject(t->h, timeout_ms) == WAIT_OBJECT_0; }
void* thread_native_handle(Thread* t) { return t->h; }
void thread_detach(Thread* t) {
    CloseHandle(t->h);
    release(t);
}
uint64_t thread_id(const Thread* t) { return t->tid; }
uint64_t thread_current_id() { return GetCurrentThreadId(); }
void thread_set_name(const char* name) { describe(GetCurrentThread(), name); }
bool thread_set_priority(Priority p) { return SetThreadPriority(GetCurrentThread(), win_priority(p)) != 0; }
bool thread_set_priority(Thread* t, Priority p) { return SetThreadPriority(t->h, win_priority(p)) != 0; }
bool thread_set_affinity(uint64_t mask) { return SetThreadAffinityMask(GetCurrentThread(), static_cast<DWORD_PTR>(mask)) != 0; }
bool thread_set_affinity(Thread* t, uint64_t mask) { return SetThreadAffinityMask(t->h, static_cast<DWORD_PTR>(mask)) != 0; }
void thread_yield() { SwitchToThread(); }
[[noreturn]] void thread_exit_current() {
    if (t_current) release(t_current);   // the thread's own share of the handle, which returning from thread_main would have given up
    ExitThread(0);
    for (;;) {}
}

bool thread_suspend(Thread* t) { return SuspendThread(t->h) != static_cast<DWORD>(-1); }
bool thread_resume(Thread* t) { return ResumeThread(t->h) != static_cast<DWORD>(-1); }
bool thread_get_pc_sp(Thread* t, uintptr_t* pc, uintptr_t* sp) {
    CONTEXT c{};
    c.ContextFlags = CONTEXT_CONTROL;
    if (!GetThreadContext(t->h, &c)) return false;
    *pc = static_cast<uintptr_t>(c.Rip);
    *sp = static_cast<uintptr_t>(c.Rsp);
    return true;
}

// ---- scheduling support (kernel/sched.cpp) ----
Thread* thread_adopt_current() {
    Thread* t = new Thread;
    HANDLE real = nullptr;
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &real, THREAD_ALL_ACCESS, FALSE, 0);
    t->h = real;
    t->tid = GetCurrentThreadId();
    t->refs.store(1);   // only the caller owns it: thread_detach closes the handle and frees it
    return t;
}
bool thread_priority_reversible() { return true; }
bool thread_set_ideal_processor(Thread* t, int cpu) {
    PROCESSOR_NUMBER pn{};
    pn.Group = 0;
    pn.Number = static_cast<BYTE>(cpu);
    return SetThreadIdealProcessorEx(t->h, &pn, nullptr) != 0;
}
bool thread_set_dynamic_boost(Thread* t, bool on) { return SetThreadPriorityBoost(t->h, on ? FALSE : TRUE) != 0; }
int thread_current_cpu() {
    PROCESSOR_NUMBER pn{};
    GetCurrentProcessorNumberEx(&pn);
    return pn.Group == 0 ? static_cast<int>(pn.Number) : -1;   // the masks name processors of group 0 only
}
uint64_t thread_cpu_time_ns(Thread* t) {
    FILETIME created{}, exited{}, kernel_time{}, user_time{};
    if (!GetThreadTimes(t ? t->h : GetCurrentThread(), &created, &exited, &kernel_time, &user_time)) return 0;
    auto to_u64 = [](const FILETIME& f) { return (static_cast<uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime; };
    return (to_u64(kernel_time) + to_u64(user_time)) * 100;
}
bool thread_set_affinity_by_id(uint64_t tid, uint64_t mask) {
    HANDLE h = OpenThread(THREAD_SET_INFORMATION | THREAD_QUERY_INFORMATION, FALSE, static_cast<DWORD>(tid));
    if (!h) return false;
    const bool ok = SetThreadAffinityMask(h, static_cast<DWORD_PTR>(mask)) != 0;
    CloseHandle(h);
    return ok;
}
bool thread_set_ideal_processor_by_id(uint64_t tid, int cpu) {
    HANDLE h = OpenThread(THREAD_SET_INFORMATION | THREAD_QUERY_INFORMATION, FALSE, static_cast<DWORD>(tid));
    if (!h) return false;
    PROCESSOR_NUMBER pn{};
    pn.Number = static_cast<BYTE>(cpu);
    const bool ok = SetThreadIdealProcessorEx(h, &pn, nullptr) != 0;
    CloseHandle(h);
    return ok;
}
int thread_ideal_processor_by_id(uint64_t tid) {
    HANDLE h = OpenThread(THREAD_QUERY_INFORMATION, FALSE, static_cast<DWORD>(tid));
    if (!h) return -1;
    PROCESSOR_NUMBER pn{};
    const int r = GetThreadIdealProcessorEx(h, &pn) ? pn.Number : -1;
    CloseHandle(h);
    return r;
}
Priority thread_priority_by_id(uint64_t tid) {
    HANDLE h = OpenThread(THREAD_QUERY_INFORMATION, FALSE, static_cast<DWORD>(tid));
    if (!h) return Priority::Normal;
    const int p = GetThreadPriority(h);
    CloseHandle(h);
    return p == THREAD_PRIORITY_ERROR_RETURN ? Priority::Normal : static_cast<Priority>(p);
}
bool thread_sample(uint64_t tid, ThreadPos* out, uint32_t) {
    if (!tid || !out) return false;
    if (tid == GetCurrentThreadId()) {   // a thread cannot suspend itself and go on: its own registers, here
        CONTEXT c{};
        RtlCaptureContext(&c);
        out->pc = static_cast<uintptr_t>(c.Rip);
        out->sp = static_cast<uintptr_t>(c.Rsp);
        out->bp = static_cast<uintptr_t>(c.Rbp);
        return true;
    }
    HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, static_cast<DWORD>(tid));
    if (!h) return false;
    bool ok = false;
    if (SuspendThread(h) != static_cast<DWORD>(-1)) {
        CONTEXT c{};
        c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
        if (GetThreadContext(h, &c)) {
            out->pc = static_cast<uintptr_t>(c.Rip);
            out->sp = static_cast<uintptr_t>(c.Rsp);
            out->bp = static_cast<uintptr_t>(c.Rbp);
            ok = true;
        }
        ResumeThread(h);
    }
    CloseHandle(h);
    return ok;
}

}  // namespace nxrt::os
