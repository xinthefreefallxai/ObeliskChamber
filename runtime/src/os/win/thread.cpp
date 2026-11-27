// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os threads on Windows: CreateThread with a stack *reservation* (STACK_SIZE_PARAM_IS_A_RESERVATION, as kernel/thread.cpp does),
// SetThreadPriority with the THREAD_PRIORITY_* levels, SetThreadDescription for names, SuspendThread/GetThreadContext for samplers.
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
DWORD WINAPI thread_main(void* p) {
    Thread* t = static_cast<Thread*>(p);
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
        delete t;
        return nullptr;
    }
    if (desc.name) {
        std::wstring w = win::widen(desc.name);
        SetThreadDescription(t->h, w.c_str());
    }
    if (desc.priority != Priority::Normal) SetThreadPriority(t->h, win_priority(desc.priority));
    if (!desc.suspended) ResumeThread(t->h);
    return t;
}
void thread_start(Thread* t) { ResumeThread(t->h); }
void thread_join(Thread* t) {
    WaitForSingleObject(t->h, INFINITE);
    CloseHandle(t->h);
    release(t);
}
void thread_detach(Thread* t) {
    CloseHandle(t->h);
    release(t);
}
uint64_t thread_id(const Thread* t) { return t->tid; }
uint64_t thread_current_id() { return GetCurrentThreadId(); }
void thread_set_name(const char* name) {
    std::wstring w = win::widen(name);
    SetThreadDescription(GetCurrentThread(), w.c_str());
}
bool thread_set_priority(Priority p) { return SetThreadPriority(GetCurrentThread(), win_priority(p)) != 0; }
bool thread_set_priority(Thread* t, Priority p) { return SetThreadPriority(t->h, win_priority(p)) != 0; }
bool thread_set_affinity(uint64_t mask) { return SetThreadAffinityMask(GetCurrentThread(), static_cast<DWORD_PTR>(mask)) != 0; }
bool thread_set_affinity(Thread* t, uint64_t mask) { return SetThreadAffinityMask(t->h, static_cast<DWORD_PTR>(mask)) != 0; }
void thread_yield() { SwitchToThread(); }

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

bool thread_sample(uint64_t tid, ThreadPos* out, uint32_t) {
    if (!tid || !out) return false;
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
