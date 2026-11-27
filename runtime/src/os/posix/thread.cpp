// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os threads on Linux: pthreads with an explicit stack size, names through pthread_setname_np (15 characters), priorities as nice
// values on the thread's kernel tid (setpriority(PRIO_PROCESS, tid)), affinity through sched_setaffinity on the tid. A thread created
// suspended waits on a futex-style gate until thread_start. The handle is shared between the creator and the thread (last one frees it).
// Sampling another thread (thread_sample, thread_get_pc_sp) uses the real-time signal SIGRTMIN+1: the handler records RIP/RSP/RBP of the
// interrupted context into a global slot and wakes the requester. Suspend / resume are unsupported (return false).
#include <pthread.h>
#include <signal.h>
#include <ucontext.h>
#include <sched.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <atomic>
#include <mutex>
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

void* thread_main(void* p) {
    Thread* t = static_cast<Thread*>(p);
    fault_thread_init();
    t->tid.store(static_cast<uint32_t>(gettid_()));
    futex_wake_all(&t->tid);
    if (!t->name.empty()) thread_set_name(t->name.c_str());
    while (t->go.load(std::memory_order_acquire) == 0) futex_wait(&t->go, 0, UINT32_MAX);
    if (t->prio != Priority::Normal) set_nice(gettid_(), t->prio);
    t->fn(t->arg);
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

// ---- sampling another thread -------------------------------------------------------------------------------------------------------
namespace {
// One request at a time (g_sample_mu). The handler of the targeted thread fills the slot, publishes `done` last and wakes the requester.
struct SampleSlot {
    std::atomic<uint32_t> done{0};
    std::atomic<uint32_t> tid{0};     // the thread that answered; a late answer of an earlier, timed-out request has another tid
    std::atomic<uint64_t> pc{0}, sp{0}, bp{0};
};
SampleSlot g_slot;
std::mutex g_sample_mu;
bool g_sample_installed = false;

int sample_signal() { return SIGRTMIN + 1; }

void on_sample(int, siginfo_t*, void* uc) {
    const int saved_errno = errno;
    const auto* ctx = static_cast<const ucontext_t*>(uc);
    g_slot.pc.store(static_cast<uint64_t>(ctx->uc_mcontext.gregs[REG_RIP]), std::memory_order_relaxed);
    g_slot.sp.store(static_cast<uint64_t>(ctx->uc_mcontext.gregs[REG_RSP]), std::memory_order_relaxed);
    g_slot.bp.store(static_cast<uint64_t>(ctx->uc_mcontext.gregs[REG_RBP]), std::memory_order_relaxed);
    g_slot.tid.store(static_cast<uint32_t>(gettid_()), std::memory_order_relaxed);
    g_slot.done.store(1, std::memory_order_release);
    futex_wake_all(&g_slot.done);
    errno = saved_errno;
}

bool install_sample_handler() {
    if (g_sample_installed) return true;
    struct sigaction sa{};
    sa.sa_sigaction = on_sample;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&sa.sa_mask);
    if (sigaction(sample_signal(), &sa, nullptr) != 0) return false;
    g_sample_installed = true;
    return true;
}
}  // namespace

bool thread_sample(uint64_t tid, ThreadPos* out, uint32_t timeout_ms) {
    if (!tid || !out) return false;
    std::lock_guard lk(g_sample_mu);
    if (!install_sample_handler()) return false;
    g_slot.done.store(0, std::memory_order_relaxed);
    g_slot.tid.store(0, std::memory_order_relaxed);
    if (syscall(SYS_tgkill, getpid(), static_cast<pid_t>(tid), sample_signal()) != 0) return false;   // no such thread
    const uint64_t deadline_ms = timeout_ms;
    uint64_t waited_ms = 0;
    while (g_slot.done.load(std::memory_order_acquire) == 0) {
        if (waited_ms >= deadline_ms) return false;
        const uint32_t step = static_cast<uint32_t>(deadline_ms - waited_ms < 5 ? deadline_ms - waited_ms : 5);
        futex_wait(&g_slot.done, 0, step ? step : 1);
        waited_ms += step ? step : 1;
    }
    if (g_slot.tid.load(std::memory_order_relaxed) != static_cast<uint32_t>(tid)) return false;
    out->pc = static_cast<uintptr_t>(g_slot.pc.load(std::memory_order_relaxed));
    out->sp = static_cast<uintptr_t>(g_slot.sp.load(std::memory_order_relaxed));
    out->bp = static_cast<uintptr_t>(g_slot.bp.load(std::memory_order_relaxed));
    return true;
}

bool thread_suspend(Thread*) { return false; }
bool thread_resume(Thread*) { return false; }
bool thread_get_pc_sp(Thread* t, uintptr_t* pc, uintptr_t* sp) {
    ThreadPos p;
    if (!t || !thread_sample(t->tid.load(), &p)) return false;
    if (pc) *pc = p.pc;
    if (sp) *sp = p.sp;
    return true;
}

}  // namespace nxrt::os
