// SPDX-License-Identifier: GPL-3.0-or-later
// Linux crash-path check (nxrt_crash_check): the crash handler installed by nxrt::crash_install must turn a deliberate failure in a forked
// child into a report file and the exit code the handler is told to use. Cases: a null-pointer write, abort(), a guest trap
// (crash_raise_guest) and a write to a read-only page from a second thread registered in the diag registry. Also: a fault inside
// os::fault_guarded leaves through the guard and is never reported (as on Windows, where the crash report is the last-chance filter). Standalone: it links only the
// nxrt library, not the test framework of the full suite (which needs the rest of the runtime to build).
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>

#include "nxrt/diag.h"
#include "nxrt/kernel.h"
#include "nxrt/memory.h"
#include "nxrt/write_watch.h"
#include "nxrt/os/fault.h"
#include "nxrt/os/thread.h"
#include "nxrt/symbols.h"

// The kernel code the report reaches (kernel/time.cpp) asks the test tooling for its virtual clock. src/testtools is in the nxrt library now,
// but it pulls in the graphics shell (screenshots, HDR notes), which a -DNXRT_BUILD_GFX=OFF build lacks: these weak definitions keep this
// standalone check linkable there, and the deterministic mode stays off in it.
namespace nxrt::tt {
__attribute__((weak)) bool virtual_tick(uint64_t*) { return false; }
__attribute__((weak)) bool virtual_sleep(int64_t) { return false; }
}  // namespace nxrt::tt

namespace {

int g_failures = 0;
void check(bool ok, const char* what, const std::string& detail = {}) {
    if (!ok) {
        std::printf("    FAILED: %s %s\n", what, detail.c_str());
        g_failures++;
    }
}

std::string slurp(const std::string& path) {
    std::ifstream f(path);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

int* volatile g_null = nullptr;

[[gnu::noinline]] void write_through_null() { *g_null = 42; }

enum Mode { NullWrite, Abort, GuestTrap, ThreadNullWrite };

// The child: install the handler (terminate with exit code 4), register as a thread, fail.
[[noreturn]] void child(Mode mode, const std::string& report) {
    nxrt::os::fault_thread_init();
    nxrt::symbols_load_map();
    nxrt::CrashOptions opt;
    opt.report_path = report.c_str();
    opt.terminate = true;
    opt.exit_code = 4;
    nxrt::crash_install(opt);
    nxrt::diag_register_thread("crash-check-main", nullptr);
    nxrt::diag_note_file("open", "/some/file/the/game/was/loading");
    switch (mode) {
        case NullWrite: write_through_null(); break;
        case Abort: std::abort();
        case GuestTrap: nxrt::crash_raise_guest(0xE0000001, 2);
        case ThreadNullWrite: {
            nxrt::os::Thread* t = nxrt::os::thread_create({}, [](void*) {
                nxrt::os::fault_thread_init();
                nxrt::diag_register_thread("crash-check-worker", nullptr);
                write_through_null();
            }, nullptr);
            nxrt::os::thread_join(t);
            break;
        }
    }
    _exit(99);   // the failure did not happen
}

void run(const char* name, Mode mode, int want_exit, const char* header_has, const char* detail_has) {
    std::printf("[ RUN  ] crash.%s\n", name);
    const std::string report = (std::filesystem::temp_directory_path() / (std::string("nxrt_crash_check_") + name + "_" + std::to_string(getpid()) + ".txt")).string();
    std::filesystem::remove(report);
    const int before = g_failures;
    const pid_t pid = fork();
    if (pid == 0) child(mode, report);
    int status = 0;
    waitpid(pid, &status, 0);
    check(WIFEXITED(status) && WEXITSTATUS(status) == want_exit, "child exit code", WIFEXITED(status) ? std::to_string(WEXITSTATUS(status)) : "signal " + std::to_string(WTERMSIG(status)));
    const std::string text = slurp(report);
    check(!text.empty(), "report file written");
    check(text.rfind("HOST EXCEPTION 0x", 0) == 0, "report starts with HOST EXCEPTION", text.substr(0, 60));
    check(text.find(header_has) != std::string::npos, header_has);
    if (detail_has) check(text.find(detail_has) != std::string::npos, detail_has);
    for (const char* section : {"host call stack (innermost first):", "guest call stack", "threads:", "last files opened (oldest first):",
                                "/some/file/the/game/was/loading", "crash-check-main"})
        check(text.find(section) != std::string::npos, section);
    if (g_failures != before) std::printf("---- report ----\n%s\n----\n", text.c_str());
    std::filesystem::remove(report);
    std::printf("[ %s ] crash.%s\n", g_failures == before ? " OK " : "FAIL", name);
}

// A guarded read of a no-access page above 4 GiB (a texture read from a heap page the game unmapped) with the crash handler installed and
// not terminating: fault_guarded returns false and no report is made. In a child, so a regression (the report path _exits or the default
// action kills it) cannot take the checker down. Child exit: 0 ok, 1 fault_guarded returned true, 2 a report was made, 3 no page.
std::atomic<int> g_reports{0};
volatile uint8_t g_sink = 0;
void guarded_check() {
    std::printf("[ RUN  ] crash.guarded_read_not_reported\n");
    const int before = g_failures;
    const pid_t pid = fork();
    if (pid == 0) {
        nxrt::os::fault_thread_init();
        nxrt::CrashOptions opt;
        opt.report_path = "";
        opt.terminate = false;
        opt.on_report = [](const char*, void*) { g_reports.fetch_add(1); };
        nxrt::crash_install(opt);
        void* page = mmap(reinterpret_cast<void*>(0x7000000000ull), 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (page == MAP_FAILED || reinterpret_cast<uint64_t>(page) < (4ull << 30)) _exit(3);
        const bool finished = nxrt::os::fault_guarded([](void* p) { g_sink = *static_cast<volatile uint8_t*>(p); }, page);
        _exit(finished ? 1 : g_reports.load() ? 2 : 0);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "guarded read: returns false, no report (child exit 0)",
          WIFEXITED(status) ? std::to_string(WEXITSTATUS(status)) : "signal " + std::to_string(WTERMSIG(status)));
    std::printf("[ %s ] crash.guarded_read_not_reported\n", g_failures == before ? " OK " : "FAIL");
}

// The freeze watchdog's thread dump (no thread is suspended on Linux): a registered, spinning thread must show up with a symbolised stack.
std::atomic<bool> g_spin_stop{false};
std::atomic<bool> g_spin_ready{false};
[[gnu::noinline]] void spin_in_known_function() {
    while (!g_spin_stop.load(std::memory_order_relaxed)) {}
}
void dump_check() {
    std::printf("[ RUN  ] watchdog.thread_dump\n");
    const int before = g_failures;
    nxrt::symbols_load_map();
    nxrt::os::Thread* t = nxrt::os::thread_create({}, [](void*) {
        nxrt::diag_register_thread("spinner", nullptr);
        g_spin_ready = true;
        spin_in_known_function();
        nxrt::diag_unregister_thread();
    }, nullptr);
    while (!g_spin_ready.load()) usleep(1000);
    usleep(20000);
    const std::string dump = nxrt::diag_thread_dump();
    g_spin_stop = true;
    nxrt::os::thread_join(t);
    check(dump.find("thread spinner tid=") != std::string::npos, "dump names the spinner thread");
    check(dump.find("spin_in_known_function") != std::string::npos, "dump has the spinner's stack, symbolised", dump);
    check(dump.find("cpu: user") != std::string::npos, "dump has CPU times");
    std::printf("[ %s ] watchdog.thread_dump\n", g_failures == before ? " OK " : "FAIL");
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    run("null_write", NullWrite, 4, "HOST EXCEPTION 0xC0000005 (SIGSEGV)", "writing address 0x0");
    run("abort", Abort, 4, "0xC0000409 (ABORT", nullptr);
    run("guest_trap", GuestTrap, 4, "0xE0000001 (GUEST TRAP)", nullptr);
    run("thread_null_write", ThreadNullWrite, 4, "writing address 0x0", "crash-check-worker");
    guarded_check();
    dump_check();
    std::printf("SUMMARY crash: %s\n", g_failures ? "FAILED" : "all passed");
    return g_failures ? 1 : 0;
}
