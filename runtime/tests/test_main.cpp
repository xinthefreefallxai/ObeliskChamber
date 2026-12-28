// SPDX-License-Identifier: GPL-3.0-or-later
#include "test_framework.h"
#include "project_root.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <mutex>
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
// For the whole process: a check on a thread that a case starts counts for the case too.
static std::atomic<int> g_failures = 0;
static std::atomic<bool> g_skipped = false;
void fail(const char* file, int line, const char* expr, const std::string& detail) {
    std::printf("    FAILED %s:%d: %s %s\n", file, line, expr, detail.c_str());
    std::fflush(stdout);
    g_failures++;
}
void skip(const char* why) {
    std::printf("    SKIP: %s\n", why);
    g_skipped = true;
}

namespace {
// A frame is named when the exception is thrown: a module (a Vulkan layer above all) can be unloaded before its case ends.
struct Throw {
    unsigned long thread;
    int frames;
    char where[24][64];
};
std::mutex g_throws_mutex;
Throw g_throws[4];
unsigned g_thrown = 0;      // since the case began

LONG WINAPI note_throw(EXCEPTION_POINTERS* e) {
    if (e->ExceptionRecord->ExceptionCode != 0xE06D7363u) return EXCEPTION_CONTINUE_SEARCH;   // only C++ exceptions
    const DWORD error = GetLastError();
    void* at[48];
    const int n = CaptureStackBackTrace(0, static_cast<DWORD>(std::size(at)), at, nullptr);
    int first = 0;                                    // behind this handler and what called it: from where RaiseException was
    for (int i = 0; i < n; ++i)
        if (at[i] == e->ExceptionRecord->ExceptionAddress || reinterpret_cast<DWORD64>(at[i]) == e->ContextRecord->Rip) first = i;
    Throw t;
    t.thread = GetCurrentThreadId();
    t.frames = std::min<int>(n - first, static_cast<int>(std::size(t.where)));
    for (int i = 0; i < t.frames; ++i) {
        void* base = nullptr;
        char path[MAX_PATH] = "?";
        RtlPcToFileHeader(at[first + i], &base);
        if (base) GetModuleFileNameA(static_cast<HMODULE>(base), path, sizeof path);
        const char* name = std::strrchr(path, '\\');
        const char* const pc = static_cast<char*>(at[first + i]) - (i ? 1 : 0);   // a caller: in its call, not behind it, where the next line may begin
        std::snprintf(t.where[i], sizeof t.where[i], "%.44s+0x%llx", name ? name + 1 : path, static_cast<unsigned long long>(pc - static_cast<char*>(base)));
    }
    {
        const std::lock_guard lk(g_throws_mutex);     // not before the names: asking for them may wait for the loader
        g_throws[g_thrown++ % std::size(g_throws)] = t;
    }
    SetLastError(error);
    return EXCEPTION_CONTINUE_SEARCH;
}
}  // namespace

std::string throws() {
    const std::lock_guard lk(g_throws_mutex);
    std::string s;
    const unsigned kept = std::min<unsigned>(g_thrown, std::size(g_throws));
    for (unsigned k = g_thrown - kept; k < g_thrown; ++k) {
        const Throw& t = g_throws[k % std::size(g_throws)];
        s += "    thrown (" + std::to_string(k + 1) + " of " + std::to_string(g_thrown) + ", thread " + std::to_string(t.thread) + "):";
        for (int i = 0; i < t.frames; ++i) s += std::string(" ") + t.where[i];
        s += "\n";
    }
    return s;
}
}  // namespace nxtest

int main(int argc, char** argv) {
    using namespace nxtest;
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    // The write-watch tests count faults page by page: no [memory] write_watch_coalesce unless a test turns it on.
    if (!std::getenv("NXRT_MEMORY_WRITE_WATCH_COALESCE")) _putenv_s("NXRT_MEMORY_WRITE_WATCH_COALESCE", "0");
#ifdef NXRT_TEST_GAME_REGISTER
    NXRT_TEST_GAME_REGISTER();
#endif
    // The runtime opens its shader cache only from [nvn] shader_cache / NXRT_NVN_SHADER_CACHE (no work-folder fallback),
    // so the test process points it at the game's cache unless the environment already sets it.
    if (!std::getenv("NXRT_NVN_SHADER_CACHE") && !project_root().empty()) _putenv_s("NXRT_NVN_SHADER_CACHE", project_path("work/shader_cache/spirv").c_str());
    // Tests count log lines: no [log] repeat_limit in the test process unless the environment asks for one.
    if (!std::getenv("NXRT_LOG_REPEAT_LIMIT")) _putenv_s("NXRT_LOG_REPEAT_LIMIT", "0");
    // The memory tests check what heap_commit commits: the heap is committed eagerly unless a test turns [memory] heap_lazy_commit on.
    if (!std::getenv("NXRT_MEMORY_HEAP_LAZY_COMMIT")) _putenv_s("NXRT_MEMORY_HEAP_LAZY_COMMIT", "0");
    // The graphics validation oracles count every validation error: [gfx] validation_fixes on (its two fixes are SyncVal/VUID errors
    // otherwise) unless the environment says otherwise. Players get it once the A/B says so (runtime/docs/config/frame-rate.md).
    if (!std::getenv("NXRT_GFX_VALIDATION_FIXES")) _putenv_s("NXRT_GFX_VALIDATION_FIXES", "1");
    // A shader of our own renderer that reads a texture where there is none shows magenta instead of white.
    if (!std::getenv("NXRT_GFX_OWN_LOUD_GAPS")) _putenv_s("NXRT_GFX_OWN_LOUD_GAPS", "1");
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
    AddVectoredExceptionHandler(0, note_throw);
    for (auto& c : cases()) {
        std::string full = std::string(c.group) + "." + c.name;
        if (!all && full != want && std::strcmp(c.group, want) != 0) continue;
        ran++;
        g_failures = 0;
        g_skipped = false;
        {
            const std::lock_guard lk(g_throws_mutex);
            g_thrown = 0;
        }
        std::printf("[ RUN  ] %s\n", full.c_str());
        c.fn();
        if (const int failures = g_failures) {
            failed++;
            std::printf("%s", throws().c_str());
            std::printf("[ FAIL ] %s (%d check(s) failed)\n", full.c_str(), failures);
        } else if (g_skipped) {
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
