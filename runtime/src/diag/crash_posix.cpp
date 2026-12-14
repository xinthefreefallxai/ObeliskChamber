// SPDX-License-Identifier: GPL-3.0-or-later
// Crash handler on Linux (declared in nxrt/diag.h; the Windows one is crash.cpp, whose report layout this one follows line for line, see
// crash_build_report() in diag.h). The pieces that were Windows exception machinery become signals:
//   * memory faults (SIGSEGV / SIGBUS, stack overflow included) arrive through nxrt::os::fault_add_handler at the lowest priority, after
//     lazy commit, write-watch and zero-fill handlers declined; the report is written from inside the handler, on the thread's alternate
//     signal stack (os::fault_thread_init gives every thread one);
//   * SIGILL, SIGFPE, SIGABRT, SIGBUS-from-elsewhere and SIGTRAP have their own sigaction (SA_ONSTACK); abort(), std::terminate and
//     crash_raise_guest() (a guest trap / untranslated instruction / svcBreak, Windows' RaiseException 0xE000000x) end up there too;
//   * the report header keeps the "HOST EXCEPTION 0x<code>" shape with the Windows status code of the same meaning (0xC0000005 for a bad
//     access, 0xE0000001/2/3 for the guest codes) and names the signal in parentheses, so tools that read the first line keep working;
//   * host frames: _Unwind_Backtrace through .eh_frame on the faulting thread, a frame-pointer walk when that gives nothing (stackwalk.h),
//     named by symbols.h (ELF symbol table / dladdr); the "host page" line is the /proc/self/maps entry of the faulting address;
//   * there are no minidumps and no heap-corruption / invalid-parameter / pure-call hooks (glibc aborts through SIGABRT, which is reported);
//     a watchdog (SIGALRM, 10 s) ends the process when the report itself hangs, e.g. a fault inside malloc that the report then needs.
// Idea from smo-recomp runtime/core/hostrt.c crash_filter; written here from scratch.
#ifndef _WIN32
#include <fcntl.h>
#include <signal.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "nxrt/abi.h"
#include "nxrt/config.h"
#include "nxrt/diag.h"
#include "nxrt/dispatch.h"
#include "nxrt/gauge.h"
#include "nxrt/log.h"
#include "nxrt/memory.h"
#include "nxrt/os/fault.h"
#include "nxrt/os/proc.h"
#include "nxrt/os/thread.h"
#include "nxrt/runtime.h"
#include "nxrt/symbols.h"
#include "nxrt/write_watch.h"
#include "stackwalk.h"

namespace nxrt {
namespace {

constexpr uint32_t kTrapCode = 0xE0000001u;
constexpr uint32_t kUntranslatedCode = 0xE0000002u;
constexpr uint32_t kGuestBreakCode = 0xE0000003u;
constexpr uint32_t kAccessViolationCode = 0xC0000005u;
constexpr uint32_t kIllegalInstructionCode = 0xC000001Du;
constexpr uint32_t kFloatingPointCode = 0xC0000094u;
constexpr uint32_t kFailFastCode = 0xC0000409u;
constexpr uint32_t kSignalBase = 0xC1000000u;   // any other signal: this | signal number
constexpr size_t kMaxHostFrames = 32;
constexpr int kMaxGuestFrames = 24;
constexpr unsigned kReportWatchSeconds = 10;

std::mutex g_install_mu;
bool g_installed = false;
void* g_fault_token = nullptr;
struct sigaction g_prev[NSIG];
bool g_hooked[NSIG] = {};

bool g_path_given = false;
std::string g_path;
bool g_terminate = true;
uint32_t g_exit_code = 4;
void (*g_on_report)(const char*, void*) = nullptr;
void* g_user = nullptr;
std::terminate_handler g_prev_terminate = nullptr;

std::atomic<uint32_t> g_handler_tid{0};   // the thread whose report is being written; 0 = none
std::atomic<uint32_t> g_reports{0};
const char* g_failure_what = nullptr;     // the header of a runtime failure report (abort, std::terminate)
thread_local uint32_t t_guest_code = 0;   // set by crash_raise_guest before it raises SIGTRAP

// What the report is about, gathered by whoever caught the failure.
struct Crash {
    uint32_t code = 0;
    const char* signal_name = nullptr;
    uint64_t rip = 0, rsp = 0, rbp = 0;
    bool have_access = false;
    uint64_t access_addr = 0;
    bool is_write = false;
    const ucontext_t* uc = nullptr;
};

__attribute__((format(printf, 2, 3))) void appendf(std::string& out, const char* fmt, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    va_list ap2;
    va_copy(ap2, ap);
    int n = std::vsnprintf(buf, sizeof buf, fmt, ap);
    if (n >= 0 && static_cast<size_t>(n) < sizeof buf) {
        out.append(buf, static_cast<size_t>(n));
    } else if (n > 0) {
        std::string big(static_cast<size_t>(n) + 1, '\0');
        std::vsnprintf(big.data(), big.size(), fmt, ap2);
        out.append(big.data(), static_cast<size_t>(n));
    }
    va_end(ap);
    va_end(ap2);
}

bool readable(uint64_t addr, uint64_t n) { return detail::readable_range(addr, n); }

// <exe path without extension>_crash.txt
std::string default_report_path() {
    std::string p = os::exe_path();
    size_t slash = p.find_last_of('/');
    size_t dot = p.find_last_of('.');
    if (dot != std::string::npos && (slash == std::string::npos || dot > slash)) p.erase(dot);
    return p + "_crash.txt";
}

bool write_file(const std::string& path, const std::string& text) {
    const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return false;
    size_t done = 0;
    while (done < text.size()) {
        const ssize_t w = write(fd, text.data() + done, text.size() - done);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) break;
        done += static_cast<size_t>(w);
    }
    close(fd);
    return done == text.size();
}

// The /proc/self/maps line that holds `addr` (the Linux "host page" line), "" when none. Reads in small pieces; no big buffers.
std::string maps_line_for(uint64_t addr) {
    const int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return {};
    std::string result, line;
    char buf[4096];
    bool done = false;
    auto check = [&](const std::string& l) {
        unsigned long long lo = 0, hi = 0;
        if (std::sscanf(l.c_str(), "%llx-%llx", &lo, &hi) == 2 && addr >= lo && addr < hi) {
            result = l;
            done = true;
        }
    };
    while (!done) {
        const ssize_t n = read(fd, buf, sizeof buf);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        for (ssize_t i = 0; i < n && !done; ++i) {
            if (buf[i] == '\n') {
                check(line);
                line.clear();
            } else if (line.size() < 512) {
                line += buf[i];
            }
        }
    }
    if (!done && !line.empty()) check(line);
    close(fd);
    return result;
}

// Which part of the guest address space `a` is in (memory.h layout), for the bad-call section below (crash.cpp's, the same text).
const char* region_name(uint64_t a) {
    using namespace mem;
    if (a - kMainBase < kRemoteBase - kMainBase) return "main module";
    if (a - kSdkBase < kHeapBase - kSdkBase) return "sdk modules";
    if (a - kHeapBase < kHeapMax) return "heap";
    if (a - kAliasBase < kAliasSize) return "heap alias view";
    if (a - kStackBase < kStackSize) return "thread stacks";
    if (a - kKernelBase < kKernelSize) return "kernel region (also the native small-allocator slots)";
    return "outside the guest regions";
}

// 8 bytes of this process's memory when the page is mapped readable (crash.cpp uses ReadProcessMemory).
bool read_u64(uint64_t addr, uint64_t* v) {
    if (!addr || !readable(addr, sizeof *v)) return false;
    std::memcpy(v, reinterpret_cast<const void*>(static_cast<uintptr_t>(addr)), sizeof *v);
    return true;
}

// Up to `n` bytes at `addr` as 64-bit words, stopping at the first one that cannot be read.
void append_bytes(std::string& out, const char* label, uint64_t addr, uint64_t n) {
    appendf(out, "  %s 0x%llx (%s):", label, static_cast<unsigned long long>(addr), region_name(addr));
    uint64_t i = 0;
    for (; i < n; i += 8) {
        uint64_t v = 0;
        if (!read_u64(addr + i, &v)) break;
        if (i % 32 == 0) appendf(out, "\n    +0x%03llx", static_cast<unsigned long long>(i));
        appendf(out, " %016llx", static_cast<unsigned long long>(v));
    }
    if (i == 0) out += " not readable";
    else if (i < n) appendf(out, "\n    (not readable from +0x%llx)", static_cast<unsigned long long>(i));
    out += "\n";
}

// A guest indirect call to an address with no function: x0 and its first word (the vtable of a virtual call), as crash.cpp reports it.
void append_bad_call(std::string& out, ::Ctx* gctx) {
    uint64_t target = 0;
    if (!gctx || !last_bad_call(&target)) return;
    appendf(out, "bad call target 0x%llx, returning to 0x%llx; object in x0 and its first word (vtable of a virtual call):\n",
            static_cast<unsigned long long>(target), static_cast<unsigned long long>(lr(gctx)));
    const uint64_t obj = reg(gctx, 0);
    if (obj < 0x10000) {
        appendf(out, "  x0 0x%llx: NULL (for a virtual call, its vtable read was answered with zeros by [memory] unmapped_access)\n",
                static_cast<unsigned long long>(obj));
        return;
    }
    append_bytes(out, "x0", obj, 64);
    uint64_t vt = 0;
    if (read_u64(obj, &vt)) append_bytes(out, "vtable", vt, 256);
}

std::string build_report(const Crash& cr, uint32_t tid) {
    g_reports.fetch_add(1, std::memory_order_relaxed);
    std::string out;
    const uint64_t rip = cr.rip;
    const std::vector<ThreadRecord> threads = diag_threads();

    std::string tname = "unregistered";
    bool named = false;
    ::Ctx* gctx = nullptr;
    for (const auto& t : threads) {
        if (t.host_tid != tid) continue;
        if (!named) {
            tname = t.name.empty() ? std::string("(unnamed)") : t.name;
            named = true;
        }
        if (!gctx && t.ctx) gctx = t.ctx;
    }
    if (tid == static_cast<uint32_t>(os::thread_current_id())) gctx = diag_thread_ctx();
    if (gctx && !readable(reinterpret_cast<uint64_t>(gctx), sizeof(::Ctx))) gctx = nullptr;

    // Header.
    const char* code_name = nullptr;
    char sig_name[48];
    if (cr.code == kTrapCode) code_name = "GUEST TRAP";
    else if (cr.code == kUntranslatedCode) code_name = "UNTRANSLATED INSTRUCTION";
    else if (cr.code == kGuestBreakCode) code_name = "GUEST BREAK (svcBreak)";
    else if (cr.code == kFailFastCode) code_name = g_failure_what ? g_failure_what : "FAIL FAST";
    else if (cr.signal_name) {
        std::snprintf(sig_name, sizeof sig_name, "%s", cr.signal_name);
        code_name = sig_name;
    }
    if (code_name) {
        appendf(out, "HOST EXCEPTION 0x%08lX (%s) at host address 0x%llx on thread %s (tid %lu)\n", static_cast<unsigned long>(cr.code),
                code_name, static_cast<unsigned long long>(rip), tname.c_str(), static_cast<unsigned long>(tid));
    } else {
        appendf(out, "HOST EXCEPTION 0x%08lX at host address 0x%llx on thread %s (tid %lu)\n", static_cast<unsigned long>(cr.code),
                static_cast<unsigned long long>(rip), tname.c_str(), static_cast<unsigned long>(tid));
    }
    appendf(out, "  in %s\n", symbols_describe(rip).c_str());
    if (*app_build()) appendf(out, "  build: %s\n", app_build());
    if (cr.code == kAccessViolationCode && cr.have_access) {
        appendf(out, "  %s address 0x%llx\n", cr.is_write ? "writing" : "reading", static_cast<unsigned long long>(cr.access_addr));
        const std::string line = maps_line_for(cr.access_addr);
        if (!line.empty()) appendf(out, "  host page: /proc/self/maps: %s\n", line.c_str());
        else appendf(out, "  host page: not mapped (no /proc/self/maps entry holds 0x%llx)\n", static_cast<unsigned long long>(cr.access_addr));
        out += mem::describe_page(cr.access_addr);
        out += mem::ww::describe_page(cr.access_addr);
    }

    // A Vulkan call that failed before the exception (gpu_diag.cpp).
    out += diag_vk_failure_text();

    if (const uint64_t g = guest_function_of(rip))
        appendf(out, "last guest function entered: f_%llx\n", static_cast<unsigned long long>(g));
    else
        out += "last guest function entered: (unknown: fault address is not inside lifted code)\n";

    // Guest registers.
    if (!gctx) {
        out += "guest registers: (no guest context on this thread)\n";
    } else {
        out += "guest registers:\n";
        for (int n = 0; n <= 30; ++n) {
            out += (n % 3 == 0) ? (n == 0 ? "  " : "\n  ") : "   ";
            appendf(out, "x%-2d %016llx", n, static_cast<unsigned long long>(reg(gctx, n)));
        }
        out += "\n";
        appendf(out, "  sp %016llx   tpidr %016llx   tpidrro %016llx\n", static_cast<unsigned long long>(sp(gctx)),
                static_cast<unsigned long long>(tpidr_el0(gctx)), static_cast<unsigned long long>(tpidrro_el0(gctx)));
    }

    if (cr.code == kTrapCode) append_bad_call(out, gctx);

    // Guest frame chain: lr of the Ctx, then the return address of every frame reachable through x29.
    if (!gctx) {
        out += "guest frame chain (x29): (none)\n";
    } else {
        appendf(out, "guest frame chain (x29): lr=0x%llx", static_cast<unsigned long long>(lr(gctx)));
        uint64_t f = fp(gctx);
        for (int i = 0; i < kMaxGuestFrames && f && readable(f, 16); ++i) {
            const uint64_t next = *reinterpret_cast<const uint64_t*>(static_cast<uintptr_t>(f));
            const uint64_t ret = *reinterpret_cast<const uint64_t*>(static_cast<uintptr_t>(f + 8));
            if (ret) appendf(out, " <- 0x%llx", static_cast<unsigned long long>(ret));
            if (next <= f) break;
            f = next;
        }
        out += "\n";
    }

    // Host call stack: the unwind tables of the faulting thread, else the frame-pointer chain of the captured registers.
    uint64_t frames[kMaxHostFrames] = {};
    size_t nframes = 0;
    if (tid == static_cast<uint32_t>(os::thread_current_id())) nframes = detail::capture_stack_here(cr.uc ? rip : 0, frames, kMaxHostFrames);
    if (nframes <= 1 && rip) {
        detail::HostContext hc;
        hc.Rip = rip;
        hc.Rsp = cr.rsp;
        hc.Rbp = cr.rbp;
        nframes = detail::capture_stack(&hc, frames, kMaxHostFrames);
    }
    out += "host call stack (innermost first):\n";
    if (!nframes) out += "  (none)\n";
    for (size_t i = 0; i < nframes; ++i) appendf(out, "  %s\n", symbols_describe(frames[i]).c_str());

    out += "guest call stack (innermost first):";
    uint64_t last = 0;
    bool any = false;
    for (size_t i = 0; i < nframes; ++i) {
        const uint64_t g = guest_function_of(frames[i]);
        if (!g || g == last) continue;
        appendf(out, " f_%llx", static_cast<unsigned long long>(g));
        last = g;
        any = true;
    }
    if (!any) out += " (none)";
    out += "\n";

    out += "threads:\n";
    if (threads.empty()) out += "  (none)\n";
    for (const auto& t : threads) {
        char lrbuf[32] = "-";
        if (t.ctx && readable(reinterpret_cast<uint64_t>(t.ctx), sizeof(::Ctx)))
            std::snprintf(lrbuf, sizeof lrbuf, "0x%llx", static_cast<unsigned long long>(lr(t.ctx)));
        appendf(out, "  %s tid=%lu guest_tid=%llu lr=%s\n", t.name.empty() ? "(unnamed)" : t.name.c_str(),
                static_cast<unsigned long>(t.host_tid), static_cast<unsigned long long>(t.guest_tid), lrbuf);
    }

    const std::vector<std::string> files = diag_recent_files();
    out += "last files opened (oldest first):\n";
    if (files.empty()) out += "  (none)\n";
    for (const auto& f : files) appendf(out, "  %s\n", f.c_str());

    out += frame_times_summary(30.0);
    return out;
}

char g_hint[1024] = {};
char g_mem_hint[256] = {};

std::string likely_cause() {
    char hint[sizeof g_hint], mem[sizeof g_mem_hint];
    std::unique_lock<std::mutex> lk(g_install_mu, std::try_to_lock);
    std::memcpy(hint, g_hint, sizeof hint);
    std::memcpy(mem, g_mem_hint, sizeof mem);
    if (lk.owns_lock()) lk.unlock();
    hint[sizeof hint - 1] = mem[sizeof mem - 1] = 0;
    std::string out;
    if (mem[0]) out += std::string("LIKELY CAUSE: ") + mem + "\n";
    if (hint[0]) out += std::string("LIKELY CAUSE: ") + hint + "\n";
    return out;
}

void emit(const std::string& report) {
    const std::string cause = likely_cause();
    const std::string text = cause.empty() ? report : cause + "\n" + report;
    for (size_t pos = 0; pos < text.size();) {
        size_t eol = text.find('\n', pos);
        if (eol == std::string::npos) eol = text.size();
        NXLOG_E("crash", "%.*s", static_cast<int>(eol - pos), text.data() + pos);
        pos = eol + 1;
    }
    log_flush();
    const std::string path = g_path_given ? g_path : default_report_path();
    if (!path.empty()) write_file(path, text);
    std::fwrite(text.data(), 1, text.size(), stderr);
    std::fflush(stderr);
    if (g_on_report) g_on_report(text.c_str(), g_user);
}

[[noreturn]] void second_exception() {
    static const char msg[] = "nxrt: second exception inside the crash handler, terminating\n";
    if (write(2, msg, sizeof msg - 1) < 0) {}
    _exit(static_cast<int>(g_exit_code));
}

void on_report_hang(int) {
    static const char msg[] = "nxrt: the crash report did not finish, terminating\n";
    if (write(2, msg, sizeof msg - 1) < 0) {}
    _exit(static_cast<int>(g_exit_code));
}

// Takes the handler for this thread: the same thread failing again inside it ends the process; another thread failing at the same time
// waits, so the first report is written whole (the owner terminates the process, or in tests releases the handler).
void enter_handler() {
    const uint32_t me = static_cast<uint32_t>(os::thread_current_id());
    for (;;) {
        uint32_t owner = 0;
        if (g_handler_tid.compare_exchange_strong(owner, me)) break;
        if (owner == me) second_exception();
        usleep(50 * 1000);
    }
    if (g_terminate) alarm(kReportWatchSeconds);   // SIGALRM -> on_report_hang: a report stuck on a lock the failing code held ends the process
}
void leave_handler() {
    if (g_terminate) alarm(0);
    g_handler_tid = 0;
}

void fill_from_context(Crash& cr, const ucontext_t* uc) {
    cr.uc = uc;
    if (!uc) return;
    cr.rip = static_cast<uint64_t>(uc->uc_mcontext.gregs[REG_RIP]);
    cr.rsp = static_cast<uint64_t>(uc->uc_mcontext.gregs[REG_RSP]);
    cr.rbp = static_cast<uint64_t>(uc->uc_mcontext.gregs[REG_RBP]);
}

// Reports and, when asked to, ends the process. Returns when the handler may let the failure take its course (tests).
void report_and_finish(const Crash& cr) {
    enter_handler();
    emit(build_report(cr, static_cast<uint32_t>(os::thread_current_id())));
    if (g_terminate) _exit(static_cast<int>(g_exit_code));
    leave_handler();
}

os::FaultAction on_memory_fault(const os::FaultInfo& fi, void*) {
    Crash cr;
    cr.code = kAccessViolationCode;
    cr.signal_name = "SIGSEGV";
    fill_from_context(cr, static_cast<const ucontext_t*>(fi.context));
    cr.rip = fi.pc;
    cr.have_access = true;
    cr.access_addr = fi.address;
    cr.is_write = fi.is_write;
    report_and_finish(cr);
    return os::FaultAction::Continue;   // not terminating (tests): the next hook gets it, and the default action ends the process
}

void on_signal(int sig, siginfo_t* si, void* uc) {
    Crash cr;
    fill_from_context(cr, static_cast<const ucontext_t*>(uc));
    switch (sig) {
        case SIGILL: cr.code = kIllegalInstructionCode; cr.signal_name = "SIGILL"; break;
        case SIGFPE: cr.code = kFloatingPointCode; cr.signal_name = "SIGFPE"; break;
        case SIGBUS:
            cr.code = kAccessViolationCode;
            cr.signal_name = "SIGBUS";
            cr.have_access = true;
            cr.access_addr = reinterpret_cast<uint64_t>(si->si_addr);
            break;
        case SIGABRT:
            cr.code = kFailFastCode;
            cr.signal_name = "SIGABRT";
            g_failure_what = "ABORT (abort(), or std::terminate: an uncaught C++ exception)";
            break;
        case SIGTRAP:
            if (t_guest_code) {   // crash_raise_guest
                cr.code = t_guest_code;
                break;
            }
            cr.code = kSignalBase | static_cast<uint32_t>(sig);
            cr.signal_name = "SIGTRAP";
            break;
        default: cr.code = kSignalBase | static_cast<uint32_t>(sig); cr.signal_name = "signal"; break;
    }
    if (sig == SIGFPE || sig == SIGILL) cr.rip = reinterpret_cast<uint64_t>(si->si_addr);
    report_and_finish(cr);
    g_failure_what = nullptr;
    // not terminating (tests): the default action takes the signal again
    struct sigaction dfl{};
    dfl.sa_handler = SIG_DFL;
    sigemptyset(&dfl.sa_mask);
    sigaction(sig, &dfl, nullptr);
    if (sig == SIGABRT || sig == SIGTRAP) raise(sig);
}

void on_terminate() {
    Crash cr;
    cr.code = kFailFastCode;
    cr.signal_name = "terminate";
    g_failure_what = "STD::TERMINATE (an uncaught C++ exception, or one leaving a noexcept function)";
    uint64_t f[2] = {};
    if (detail::capture_stack_here(0, f, 2) > 1) cr.rip = f[1];   // [0] is this function
    cr.rsp = reinterpret_cast<uint64_t>(__builtin_frame_address(0));
    cr.rbp = cr.rsp;
    report_and_finish(cr);
    g_failure_what = nullptr;
    std::abort();
}

// [test] crash_kind / crash_after_s: a failure made on purpose from a helper thread, to check the reports (abort, terminate, segv).
void test_crash_thread(std::string kind) {
    usleep(static_cast<useconds_t>(std::clamp<int64_t>(config_get_int("test", "crash_after_s", 30), 0, 86400) * 1000000));
    NXLOG_W("crash", "[test] crash_kind = %s: failing now", kind.c_str());
    log_flush();
    if (kind == "abort") {
        std::abort();
    } else if (kind == "terminate") {
        std::thread([] { throw std::runtime_error("[test] crash_kind = terminate"); }).join();
    } else if (kind == "segv") {
        *static_cast<volatile int*>(nullptr) = 1;
    } else {
        NXLOG_W("crash", "[test] crash_kind = %s is not available on Linux (heap, purecall, invalid_parameter are Windows runtime failures)",
                kind.c_str());
        return;
    }
    NXLOG_W("crash", "[test] crash_kind = %s: the process went on", kind.c_str());
}

void hook_signal(int sig) {
    struct sigaction sa{};
    sa.sa_sigaction = on_signal;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    if (sigaction(sig, &sa, &g_prev[sig]) == 0) g_hooked[sig] = true;
}

}  // namespace

void crash_install(const CrashOptions& opt) {
    std::lock_guard<std::mutex> lk(g_install_mu);
    g_path_given = opt.report_path != nullptr;
    g_path = opt.report_path ? opt.report_path : "";
    g_terminate = opt.terminate;
    g_exit_code = opt.exit_code;
    g_on_report = opt.on_report;
    g_user = opt.user;
    if (g_installed) return;
    os::fault_thread_init();
    g_fault_token = os::fault_add_handler(os::kFaultLastChance, on_memory_fault, nullptr);   // after every handler that can repair the fault, and after fault_guarded
    for (int sig : {SIGILL, SIGFPE, SIGABRT, SIGTRAP}) hook_signal(sig);
    {
        struct sigaction sa{};
        sa.sa_handler = on_report_hang;
        sigemptyset(&sa.sa_mask);
        sigaction(SIGALRM, &sa, nullptr);
    }
    g_prev_terminate = std::set_terminate(on_terminate);
    g_installed = true;
    static std::string test_kind = config_get_str("test", "crash_kind", "");
    if (!test_kind.empty()) std::thread(test_crash_thread, test_kind).detach();
}

void crash_uninstall() {
    std::lock_guard<std::mutex> lk(g_install_mu);
    if (!g_installed) return;
    for (int sig = 1; sig < NSIG; ++sig)
        if (g_hooked[sig]) {
            sigaction(sig, &g_prev[sig], nullptr);
            g_hooked[sig] = false;
        }
    if (g_fault_token) os::fault_remove_handler(g_fault_token);
    g_fault_token = nullptr;
    std::set_terminate(g_prev_terminate);
    g_installed = false;
}

std::string crash_build_report(void* exception_pointers) {
    const auto* uc = static_cast<const ucontext_t*>(exception_pointers);
    if (!uc) return "HOST EXCEPTION: no exception information\n";
    Crash cr;
    fill_from_context(cr, uc);
    cr.code = kAccessViolationCode;
    cr.signal_name = "SIGSEGV";
    return build_report(cr, static_cast<uint32_t>(os::thread_current_id()));
}

std::string crash_report_path() { return g_path_given ? g_path : default_report_path(); }

void crash_set_hint(const char* text) {
    std::lock_guard<std::mutex> lk(g_install_mu);
    std::snprintf(g_hint, sizeof g_hint, "%s", text ? text : "");
}

void crash_set_memory_hint(const char* text) {
    std::lock_guard<std::mutex> lk(g_install_mu);
    std::snprintf(g_mem_hint, sizeof g_mem_hint, "%s", text ? text : "");
}

uint32_t crash_exceptions_reported() { return g_reports.load(std::memory_order_relaxed); }

void crash_raise_guest(uint32_t code, uint32_t fallback_exit_code) {
    t_guest_code = code;
    raise(SIGTRAP);
    t_guest_code = 0;
    _exit(static_cast<int>(fallback_exit_code));   // no handler took it (not installed), or tests let it go
}

}  // namespace nxrt
#endif  // !_WIN32
