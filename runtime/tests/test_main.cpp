// SPDX-License-Identifier: GPL-3.0-or-later
#include "test_framework.h"
#include "project_root.h"
#include "nxrt/log.h"
#include "nxrt/os/os.h"

#include <cstdlib>
#ifndef _WIN32
#include <malloc.h>
#endif
#include <cstring>
#include <set>

#ifdef NXRT_TEST_GAME_REGISTER
void NXRT_TEST_GAME_REGISTER();     // the test game (CMakeLists.txt NXRT_TEST_GAME): the tests run with its tables registered (docs/GAME_BOUNDARY.md)
#endif

namespace nxtest {
std::vector<Case>& cases() {
    static std::vector<Case> v;
    return v;
}
std::vector<Child>& children() {
    static std::vector<Child> v;
    return v;
}
static thread_local int t_failures = 0;
static thread_local bool t_skipped = false;
void fail(const char* file, int line, const char* expr, const std::string& detail) {
    std::printf("    FAILED %s:%d: %s %s\n", file, line, expr, detail.c_str());
    std::fflush(stdout);
    t_failures++;
}
void skip(const char* why) {
    std::printf("    SKIP: %s\n", why);
    t_skipped = true;
}
}  // namespace nxtest

static int run_tests(int argc, char** argv) {
    using namespace nxtest;
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    // The write-watch tests count faults page by page: no [memory] write_watch_coalesce unless a test turns it on.
    if (!std::getenv("NXRT_MEMORY_WRITE_WATCH_COALESCE")) nxrt::os::setenv_utf8("NXRT_MEMORY_WRITE_WATCH_COALESCE", "0");
#ifdef NXRT_TEST_GAME_REGISTER
    NXRT_TEST_GAME_REGISTER();
#endif
    // The runtime opens its shader cache only from [nvn] shader_cache / NXRT_NVN_SHADER_CACHE (no work-folder fallback),
    // so the test process points it at the game's cache unless the environment already sets it.
    if (!std::getenv("NXRT_NVN_SHADER_CACHE") && !project_root().empty()) nxrt::os::setenv_utf8("NXRT_NVN_SHADER_CACHE", project_path("work/shader_cache/spirv").c_str());
    // Tests count log lines: no [log] repeat_limit in the test process unless the environment asks for one.
    if (!std::getenv("NXRT_LOG_REPEAT_LIMIT")) nxrt::os::setenv_utf8("NXRT_LOG_REPEAT_LIMIT", "0");
    // The memory tests check what heap_commit commits: the heap is committed eagerly unless a test turns [memory] heap_lazy_commit on.
    if (!std::getenv("NXRT_MEMORY_HEAP_LAZY_COMMIT")) nxrt::os::setenv_utf8("NXRT_MEMORY_HEAP_LAZY_COMMIT", "0");
    // The graphics validation oracles count every validation error: [gfx] validation_fixes on (its two fixes are SyncVal/VUID errors
    // otherwise) unless the environment says otherwise. Players get it once the A/B says so (runtime/docs/config/frame-rate.md).
    if (!std::getenv("NXRT_GFX_VALIDATION_FIXES")) nxrt::os::setenv_utf8("NXRT_GFX_VALIDATION_FIXES", "1");
    if (argc >= 2 && !std::strcmp(argv[1], "--list")) {
        std::set<std::string> groups;
        for (auto& c : cases()) groups.insert(c.group);
        for (auto& g : groups) std::printf("%s\n", g.c_str());
        return 0;
    }
    if (argc >= 3 && !std::strcmp(argv[1], "--child")) {
        for (auto& c : children())
            if (!std::strcmp(c.name, argv[2])) return c.fn(argc - 3, argv + 3);
        std::fprintf(stderr, "no child mode %s\n", argv[2]);
        return 90;
    }
    const char* want = argc >= 2 ? argv[1] : "--all";
    bool all = !std::strcmp(want, "--all");
    int passed = 0, failed = 0, skipped = 0, ran = 0;
    for (auto& c : cases()) {
        std::string full = std::string(c.group) + "." + c.name;
        if (!all && full != want && std::strcmp(c.group, want) != 0) continue;
        ran++;
        t_failures = 0;
        t_skipped = false;
        std::printf("[ RUN  ] %s\n", full.c_str());
        c.fn();
        if (t_failures) {
            failed++;
            std::printf("[ FAIL ] %s (%d check(s) failed)\n", full.c_str(), t_failures);
        } else if (t_skipped) {
            skipped++;
            std::printf("[ SKIP ] %s\n", full.c_str());
        } else {
            passed++;
            std::printf("[  OK  ] %s\n", full.c_str());
        }
    }
    if (!ran) {
        std::printf("no test matches '%s'\n", want);
        return 2;
    }
    std::printf("SUMMARY %s: %d passed, %d failed, %d skipped (of %d)\n", want, passed, failed, skipped, ran);
    return failed ? 1 : 0;
}

// Windows links the test executable with a 64 MiB main stack (/STACK in CMakeLists.txt): several cases run deep guest call chains on the host
// stack. Linux has no link-time stack size for the main thread (it is the shell's `ulimit -s`, 8 MiB), so the tests run on a thread whose stack
// is 64 MiB; main only waits for it and returns its status.
// Host buffers of the tests (stack arrays, vectors) are passed to the HLE services as IPC buffer descriptors, which hold 39-bit addresses.
// Windows gets that from /HIGHENTROPYVA:NO (everything below 2 GiB). Linux: the executable is linked -no-pie (static data and the brk heap
// are low), the test thread's stack is mapped below 0x60'0000'0000 (ThreadDesc::stack_below) and malloc is kept on the brk heap (one
// arena, a 32 MiB mmap threshold) so that vectors and strings land low too.
#ifdef _WIN32
int main(int argc, char** argv) { return run_tests(argc, argv); }
#else
namespace {
struct MainArgs {
    int argc;
    char** argv;
    int rc;
};
}  // namespace

int main(int argc, char** argv) {
    mallopt(M_ARENA_MAX, 1);
    mallopt(M_MMAP_THRESHOLD, 32 << 20);
    mallopt(M_TRIM_THRESHOLD, 256 << 20);
    MainArgs a{argc, argv, 1};
    nxrt::os::fault_thread_init();       // the main thread too: a fault here must still reach the handlers
    nxrt::os::ThreadDesc d;
    d.stack_size = 64u << 20;
    d.stack_below = nxrt::os::kLowStackLimit;   // stack buffers of the tests go into 39-bit IPC descriptors (see the comment on main below)
    d.name = "nxrt_tests";
    nxrt::os::Thread* t = nxrt::os::thread_create(d, [](void* p) { auto* m = static_cast<MainArgs*>(p); m->rc = run_tests(m->argc, m->argv); }, &a);
    if (!t) {
        std::fprintf(stderr, "cannot create the 64 MiB test thread\n");
        return 99;
    }
    nxrt::os::thread_join(t);
    // End the process without static destructors, as the runtime itself does at exit (os::exit_process): background threads of the
    // runtime (log writer, monitors, kernel timers) are still parked on condition variables, and glibc's pthread_cond_destroy of a
    // static condition variable waits for its waiters, so a normal return from main hangs when the process is started without a tty.
    nxrt::log_flush();
    std::fflush(nullptr);
    nxrt::os::process_terminate(a.rc);
}
#endif
