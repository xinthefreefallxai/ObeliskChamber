// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os threads on Linux: pthreads with an explicit stack size, names through pthread_setname_np (15 characters), priorities as nice
// values on the thread's kernel tid (setpriority(PRIO_PROCESS, tid)), affinity through sched_setaffinity on the tid. A thread created
// suspended waits on a futex-style gate until thread_start. The handle is shared between the creator and the thread (last one frees it).
// Suspend / get-context are unsupported (return false): the samplers need a signal-based scheme that a later slice adds.
#include <pthread.h>
#include <setjmp.h>
#include <sched.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <time.h>

#include <atomic>
#include <cerrno>
#include <cstring>
#include <string>

#include "nxrt/os/fault.h"
#include "nxrt/os/futex.h"
#include "nxrt/os/thread.h"

namespace nxrt::os {

struct Thread {
    pthread_t th{};
    std::atomic<uint32_t> tid{0};     // kernel tid, published by the thread itself when it starts
    std::atomic<uint32_t> go{1};      // 0 while created suspended
    std::atomic<int> refs{2};
    ThreadFn fn = nullptr;
    void* arg = nullptr;
    std::string name;
    Priority prio = Priority::Normal;
};

namespace {
void release(Thread* t) {
    if (t->refs.fetch_sub(1) == 1) delete t;
}
int nice_of(Priority p) {
    switch (p) {
        case Priority::Idle: return 19;
        case Priority::Lowest: return 10;
        case Priority::BelowNormal: return 5;
        case Priority::Normal: return 0;
        case Priority::AboveNormal: return -2;
        case Priority::Highest: return -5;
        case Priority::TimeCritical: return -10;
    }
    return 0;
}
pid_t gettid_() { return static_cast<pid_t>(syscall(SYS_gettid)); }
bool set_nice(pid_t tid, Priority p) { return setpriority(PRIO_PROCESS, static_cast<id_t>(tid), nice_of(p)) == 0; }

thread_local jmp_buf* t_exit_jmp = nullptr;   // thread_exit_current's target: this thread's start routine

void* thread_main(void* p) {
    Thread* t = static_cast<Thread*>(p);
    fault_thread_init();
    t->tid.store(static_cast<uint32_t>(gettid_()));
    futex_wake_all(&t->tid);
    if (!t->name.empty()) thread_set_name(t->name.c_str());
    while (t->go.load(std::memory_order_acquire) == 0) futex_wait(&t->go, 0, UINT32_MAX);
    if (t->prio != Priority::Normal) set_nice(gettid_(), t->prio);
    jmp_buf jb;
    t_exit_jmp = &jb;
    if (setjmp(jb) == 0) t->fn(t->arg);   // thread_exit_current lands here too
    t_exit_jmp = nullptr;
    release(t);
    return nullptr;
}
bool set_affinity_tid(pid_t tid, uint64_t mask) {
    cpu_set_t set;
    CPU_ZERO(&set);
    for (int i = 0; i < 64 && i < CPU_SETSIZE; i++)
        if (mask >> i & 1) CPU_SET(i, &set);
    return sched_setaffinity(tid, sizeof set, &set) == 0;
}
}  // namespace

Thread* thread_create(const ThreadDesc& desc, ThreadFn fn, void* arg) {
    Thread* t = new Thread;
    t->fn = fn;
    t->arg = arg;
    t->prio = desc.priority;
    if (desc.name) t->name = desc.name;
    t->go.store(desc.suspended ? 0 : 1);
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    if (desc.stack_size) pthread_attr_setstacksize(&attr, desc.stack_size);
    int rc = pthread_create(&t->th, &attr, thread_main, t);
    pthread_attr_destroy(&attr);
    if (rc != 0) {
        delete t;
        return nullptr;
    }
    // wait for the kernel tid so thread_id() / priorities work on the returned handle
    while (t->tid.load(std::memory_order_acquire) == 0) futex_wait(&t->tid, 0, 10);
    return t;
}
void thread_start(Thread* t) {
    t->go.store(1, std::memory_order_release);
    futex_wake_all(&t->go);
}
void thread_join(Thread* t) {
    thread_start(t);   // a thread never started would otherwise never end
    pthread_join(t->th, nullptr);
    release(t);
}
void thread_detach(Thread* t) {
    pthread_detach(t->th);
    release(t);
}
uint64_t thread_id(const Thread* t) { return t->tid.load(); }
uint64_t thread_current_id() { return static_cast<uint64_t>(gettid_()); }
void thread_set_name(const char* name) {
    char buf[16];
    std::strncpy(buf, name, sizeof buf - 1);
    buf[sizeof buf - 1] = '\0';
    pthread_setname_np(pthread_self(), buf);
}
bool thread_set_priority(Priority p) { return set_nice(gettid_(), p); }
bool thread_set_priority(Thread* t, Priority p) { return set_nice(static_cast<pid_t>(t->tid.load()), p); }
bool thread_set_affinity(uint64_t mask) { return set_affinity_tid(gettid_(), mask); }
bool thread_set_affinity(Thread* t, uint64_t mask) { return set_affinity_tid(static_cast<pid_t>(t->tid.load()), mask); }
void thread_yield() { sched_yield(); }
[[noreturn]] void thread_exit_current() {
    if (t_exit_jmp) longjmp(*t_exit_jmp, 1);
    pthread_exit(nullptr);
}

bool thread_suspend(Thread*) { return false; }
bool thread_resume(Thread*) { return false; }
bool thread_get_pc_sp(Thread*, uintptr_t*, uintptr_t*) { return false; }

// ---- scheduling support (kernel/sched.cpp) ----
Thread* thread_adopt_current() {
    Thread* t = new Thread;
    t->th = pthread_self();
    t->tid.store(static_cast<uint32_t>(gettid_()));
    t->refs.store(1);   // only the caller owns it: thread_detach frees it
    return t;
}
// nice values only go up without privilege: a priority lowered below Normal cannot be raised again
bool thread_priority_reversible() { return false; }
bool thread_set_ideal_processor(Thread*, int) { return false; }
bool thread_set_dynamic_boost(Thread*, bool) { return false; }
int thread_current_cpu() { return sched_getcpu(); }
uint64_t thread_cpu_time_ns(Thread* t) {
    clockid_t cid = CLOCK_THREAD_CPUTIME_ID;
    if (t && pthread_getcpuclockid(t->th, &cid) != 0) return 0;
    timespec ts;
    if (clock_gettime(cid, &ts) != 0) return 0;
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}
bool thread_set_affinity_by_id(uint64_t tid, uint64_t mask) { return set_affinity_tid(static_cast<pid_t>(tid), mask); }
bool thread_set_ideal_processor_by_id(uint64_t, int) { return false; }
int thread_ideal_processor_by_id(uint64_t) { return -1; }
Priority thread_priority_by_id(uint64_t tid) {
    errno = 0;
    const int n = getpriority(PRIO_PROCESS, static_cast<id_t>(tid));
    if (errno != 0) return Priority::Normal;
    if (n >= 15) return Priority::Idle;
    if (n >= 8) return Priority::Lowest;
    if (n >= 3) return Priority::BelowNormal;
    if (n > -1) return Priority::Normal;
    if (n > -4) return Priority::AboveNormal;
    if (n > -8) return Priority::Highest;
    return Priority::TimeCritical;
}

}  // namespace nxrt::os
