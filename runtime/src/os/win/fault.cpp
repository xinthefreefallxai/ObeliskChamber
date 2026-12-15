// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os fault dispatch on Windows: two vectored exception handlers (one added "first", one "last", as memory.cpp / write_watch.cpp
// and crash.cpp do with AddVectoredExceptionHandler(1/0, ...)) that translate EXCEPTION_ACCESS_VIOLATION into FaultInfo and call the
// registered handlers by priority. Priority > 0 goes to the first-class dispatcher, the rest to the other.
#include <windows.h>

#include <atomic>
#include <mutex>
#include <vector>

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
std::atomic<Node*> g_head[2];   // [0]: priority <= 0, [1]: priority > 0; sorted by descending priority, nodes are never freed
void* g_veh[2];

LONG dispatch(int cls, EXCEPTION_POINTERS* ep) {
    const EXCEPTION_RECORD* er = ep->ExceptionRecord;
    if (er->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || er->NumberParameters < 2) return EXCEPTION_CONTINUE_SEARCH;
    FaultInfo fi{static_cast<uintptr_t>(er->ExceptionInformation[1]), er->ExceptionInformation[0] == 1,
                 static_cast<uintptr_t>(ep->ContextRecord->Rip), ep, er->ExceptionInformation[0] == 8};   // kind: 0 read, 1 write, 8 execute
    for (Node* n = g_head[cls].load(std::memory_order_acquire); n; n = n->next.load(std::memory_order_acquire)) {
        if (n->dead.load(std::memory_order_relaxed)) continue;
        if (n->fn(fi, n->user) == FaultAction::Retry) return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
LONG WINAPI dispatch_last(EXCEPTION_POINTERS* ep) { return dispatch(0, ep); }
LONG WINAPI dispatch_first(EXCEPTION_POINTERS* ep) { return dispatch(1, ep); }

}  // namespace

void* fault_add_handler(int priority, FaultHandler fn, void* user) {
    std::lock_guard lk(g_mu);
    int cls = priority > 0 ? 1 : 0;
    if (!g_veh[cls]) {
        g_veh[cls] = AddVectoredExceptionHandler(cls ? 1 : 0, cls ? dispatch_first : dispatch_last);
        if (!g_veh[cls]) return nullptr;
    }
    Node* n = new Node{priority, fn, user};
    std::atomic<Node*>* link = &g_head[cls];
    for (Node* cur = link->load(); cur && cur->priority >= priority; cur = link->load()) link = &cur->next;
    n->next.store(link->load(), std::memory_order_relaxed);
    link->store(n, std::memory_order_release);
    return n;
}
void fault_remove_handler(void* token) {
    if (token) static_cast<Node*>(token)->dead.store(true);
}
void fault_thread_init() {}

// clang's __try only covers calls it cannot prove never throw (see vm.cpp g_guarded_copy). fn is called through a volatile copy, so
// LTO can't resolve it to a known function, infer nounwind and drop the handler (or inline fn into the __try body).
static void guarded_call(void (*fn)(void*), void* arg) {
    void (*volatile f)(void*) = fn;
    f(arg);
}

bool fault_guarded(void (*fn)(void*), void* arg) {
    __try {
        guarded_call(fn, arg);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

}  // namespace nxrt::os
