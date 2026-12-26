// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os fault dispatch on Linux: one SIGSEGV + SIGBUS sigaction (SA_SIGINFO | SA_ONSTACK | SA_NODEFER) installed on first use.
// The registered handlers live in an append-only list sorted by priority; readers (the signal handler) walk it with acquire loads and
// skip nodes marked dead, so adding and removing needs no lock on the fault path. A handler that returns Retry makes the kernel re-run the
// faulting instruction when the signal handler returns. When none does, the previously installed action gets the signal (a chained handler
// is called, SIG_DFL is restored and the access retried so the process dies with the usual signal). Inside fault_guarded, a fault no
// repairing handler fixed leaves through the guard before any last-chance handler (kFaultLastChance: the crash report) runs. A fault inside a handler that itself
// faults, three deep, also falls to the default action instead of recursing forever.
#include <setjmp.h>
#include <signal.h>
#include <sys/mman.h>
#include <ucontext.h>

#include <atomic>
#include <cstdint>
#include <cerrno>
#include <cstdlib>
#include <mutex>

#include "nxrt/os/fault.h"

namespace nxrt::os {
namespace {

struct Node {
    int priority;
    FaultHandler fn;
    void* user;
    std::atomic<bool> dead{false};
    std::atomic<Node*> next{nullptr};
};
std::mutex g_mu;
std::atomic<Node*> g_head{nullptr};   // descending priority, registration order within equal priorities; nodes are never freed
bool g_installed = false;
struct sigaction g_prev_segv, g_prev_bus;
constexpr size_t kAltStack = 256 * 1024;
thread_local int t_depth = 0;
// fault_guarded: the innermost active guard of this thread; a fault no handler fixed jumps back to it
struct Guard {
    sigjmp_buf jb;
    Guard* prev;
    int depth;     // t_depth when the guard was set: a jump out of a fault inside a handler skips that handler's own decrement
};
thread_local Guard* t_guard = nullptr;

struct AltStack {
    void* mem = nullptr;
    ~AltStack() {
        if (!mem) return;
        stack_t off{};
        off.ss_flags = SS_DISABLE;
        sigaltstack(&off, nullptr);
        munmap(mem, kAltStack);
    }
};

void chain(int sig, siginfo_t* si, void* uc) {
    const struct sigaction& prev = sig == SIGBUS ? g_prev_bus : g_prev_segv;
    if (prev.sa_flags & SA_SIGINFO) {
        if (prev.sa_sigaction) {
            prev.sa_sigaction(sig, si, uc);
            return;
        }
    } else if (prev.sa_handler != SIG_DFL && prev.sa_handler != SIG_IGN) {
        prev.sa_handler(sig);
        return;
    }
    // default action: reinstall it and return, the access faults again and the kernel kills the process
    struct sigaction dfl{};
    dfl.sa_handler = SIG_DFL;
    sigemptyset(&dfl.sa_mask);
    sigaction(sig, &dfl, nullptr);
}

void on_signal(int sig, siginfo_t* si, void* uc) {
    if (t_depth >= 3) {
        struct sigaction dfl{};
        dfl.sa_handler = SIG_DFL;
        sigemptyset(&dfl.sa_mask);
        sigaction(sig, &dfl, nullptr);
        return;
    }
    const int saved_errno = errno;
    auto* ctx = static_cast<ucontext_t*>(uc);
    // page-fault error code: bit 1 a write, bit 4 an instruction fetch
    FaultInfo fi{reinterpret_cast<uintptr_t>(si->si_addr), (ctx->uc_mcontext.gregs[REG_ERR] & 2) != 0,
                 static_cast<uintptr_t>(ctx->uc_mcontext.gregs[REG_RIP]), uc, (ctx->uc_mcontext.gregs[REG_ERR] & 0x10) != 0};
    t_depth++;
    for (Node* n = g_head.load(std::memory_order_acquire); n; n = n->next.load(std::memory_order_acquire)) {
        if (n->dead.load(std::memory_order_relaxed)) continue;
        if (n->priority <= kFaultLastChance && t_guard) break;   // a guarded call catches it before the crash report sees it (Windows' order)
        if (n->fn(fi, n->user) == FaultAction::Retry) {
            t_depth--;
            errno = saved_errno;
            return;
        }
    }
    t_depth--;
    if (Guard* g = t_guard) {   // no handler fixed it: leave the guarded call (the mask is restored by siglongjmp)
        errno = saved_errno;
        siglongjmp(g->jb, 1);
    }
    chain(sig, si, uc);
    errno = saved_errno;
}

bool install_locked() {
    if (g_installed) return true;
    struct sigaction sa{};
    sa.sa_sigaction = on_signal;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGSEGV, &sa, &g_prev_segv) != 0) return false;
    if (sigaction(SIGBUS, &sa, &g_prev_bus) != 0) {
        sigaction(SIGSEGV, &g_prev_segv, nullptr);
        return false;
    }
    g_installed = true;
    return true;
}

}  // namespace

void fault_thread_init() {
    thread_local AltStack alt;
    if (alt.mem) return;
    void* mem = mmap(nullptr, kAltStack, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK, -1, 0);
    if (mem == MAP_FAILED) return;
    stack_t ss{};
    ss.ss_sp = mem;
    ss.ss_size = kAltStack;
    if (sigaltstack(&ss, nullptr) != 0) {
        munmap(mem, kAltStack);
        return;
    }
    alt.mem = mem;
}

bool fault_guarded(void (*fn)(void*), void* arg) {
    // the handler must be installed before the first fault, and this thread needs its alternate stack
    static const bool installed = [] {
        std::lock_guard lk(g_mu);
        return install_locked();
    }();
    if (!installed) {
        fn(arg);
        return true;
    }
    fault_thread_init();
    Guard g;
    g.prev = t_guard;
    g.depth = t_depth;
    if (sigsetjmp(g.jb, 1) == 0) {
        t_guard = &g;
        fn(arg);
        t_guard = g.prev;
        return true;
    }
    t_guard = g.prev;
    t_depth = g.depth;
    return false;
}

void* fault_add_handler(int priority, FaultHandler fn, void* user) {
    std::lock_guard lk(g_mu);
    if (!install_locked()) return nullptr;
    fault_thread_init();   // the registering thread (usually main) can take faults on a small stack too
    Node* n = new Node{priority, fn, user};
    std::atomic<Node*>* link = &g_head;
    for (Node* cur = link->load(); cur && cur->priority >= priority; cur = link->load()) link = &cur->next;
    n->next.store(link->load(), std::memory_order_relaxed);
    link->store(n, std::memory_order_release);
    return n;
}

void fault_remove_handler(void* token) {
    if (token) static_cast<Node*>(token)->dead.store(true);
}

}  // namespace nxrt::os
