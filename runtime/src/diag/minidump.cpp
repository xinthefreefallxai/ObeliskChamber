// SPDX-License-Identifier: GPL-3.0-or-later
// [diag] minidump (declared in nxrt/diag.h): a Windows minidump of a crash (crash.cpp) or a freeze (watchdog.cpp) beside its text report.
// Windows Error Reporting's own dumps (LocalDumps) never see our crashes: the crash handler ends the process with TerminateProcess after
// its report, so the dump is written here, from a helper thread (MiniDumpWriteDump on the faulting thread itself cannot walk that thread
// reliably). Off by default; for developers' PCs only. A dump holds the process' stacks, and so values of the game's memory: it is never
// asked of players nor attached to issues, and the launcher's bug-report zip leaves it out.
#include "nxrt/diag.h"

#ifdef _WIN32
#include <windows.h>
// dbghelp.h after windows.h; the library is already linked for the symboliser (symbols.cpp)
#include <dbghelp.h>
#pragma comment(lib, "dbghelp.lib")
#endif

#include <atomic>
#include <cctype>
#include <cstdio>
#include <mutex>
#include <string>

#include "nxrt/config.h"
#include "nxrt/log.h"

#ifndef _WIN32
// Linux has no minidumps: the switch says so once in the log, and the reports are text only (crash_posix.cpp).
namespace nxrt {
bool minidump_enabled() {
    static std::once_flag once;
    std::call_once(once, [] {
        const std::string v = config_get_str("diag", "minidump", "off");
        if (!(v.empty() || v == "off" || v == "0" || v == "false"))
            NXLOG_W("crash", "[diag] minidump = %s: minidumps are written on Windows only", v.c_str());
    });
    return false;
}
std::string minidump_base(const std::string&, const char*) { return {}; }
bool minidump_write(const char*, void*, unsigned long, const char*) { return false; }
}  // namespace nxrt
#else
namespace nxrt {
namespace {

// Well below the stack-overflow path's 30 s wait (crash.cpp), which also covers building the text report (normally well under a second).
constexpr DWORD kWriteWaitMs = 15000;
constexpr int kKeep = 3;                 // <base>.dmp, <base>.1.dmp, <base>.2.dmp

std::once_flag g_mode_once;
bool g_on = false;
// One dump at a time (dbghelp is not thread safe); a second asker gets none, with a log line. symbols.cpp's g_dbghelp_mu is not taken on
// purpose: the crashing thread may hold it, and the dump suspends every other thread while it runs.
std::atomic<bool> g_busy{false};

struct Job {
    const char* base;
    EXCEPTION_POINTERS* ep;
    DWORD tid;
    BOOL ok;
    DWORD err;
    char path[MAX_PATH * 2];
};

// The dump goes to <base>.dmp.tmp first; only a finished one moves the older dumps up one place (the oldest is dropped) and takes the name
// <base>.dmp, so a writer cut short by the process ending leaves a .tmp, never a broken newest dump. No allocation: this runs in a crash.
DWORD WINAPI write_job(LPVOID arg) {
    Job* j = static_cast<Job*>(arg);
    char tmp[MAX_PATH * 2];
    std::snprintf(tmp, sizeof tmp, "%s.dmp.tmp", j->base);
    std::snprintf(j->path, sizeof j->path, "%s.dmp", j->base);
    HANDLE h = CreateFileA(tmp, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        j->err = GetLastError();
        return 0;
    }
    // "small": every thread's stack and registers, the module list (with unloaded ones), thread times and the handle table. No heap or
    // guest memory beyond what the stacks hold, so a dump stays a few MB with the guest's large reservations.
    const MINIDUMP_TYPE type = static_cast<MINIDUMP_TYPE>(MiniDumpWithThreadInfo | MiniDumpWithUnloadedModules | MiniDumpWithHandleData);
    MINIDUMP_EXCEPTION_INFORMATION mei{};
    mei.ThreadId = j->tid;
    mei.ExceptionPointers = j->ep;
    mei.ClientPointers = FALSE;
    j->ok = MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), h, type, j->ep ? &mei : nullptr, nullptr, nullptr);
    if (!j->ok) j->err = GetLastError();
    CloseHandle(h);
    if (!j->ok) {
        DeleteFileA(tmp);
        return 0;
    }
    char older[MAX_PATH * 2], newer[MAX_PATH * 2];
    for (int i = kKeep - 1; i >= 1; --i) {
        std::snprintf(older, sizeof older, "%s.%d.dmp", j->base, i);
        if (i == 1) std::snprintf(newer, sizeof newer, "%s.dmp", j->base);
        else std::snprintf(newer, sizeof newer, "%s.%d.dmp", j->base, i - 1);
        MoveFileExA(newer, older, MOVEFILE_REPLACE_EXISTING);
    }
    if (!MoveFileExA(tmp, j->path, MOVEFILE_REPLACE_EXISTING)) {
        j->err = GetLastError();
        j->ok = FALSE;
    }
    return 0;
}

void read_mode() {
    std::string v = config_get_str("diag", "minidump", "off");
    for (char& ch : v) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    if (v == "small") {
        g_on = true;
        NXLOG_I("crash", "[diag] minidump = small: on; each crash and freeze also writes a minidump beside its report (<report>.dmp, the "
                         "last %d kept). Dumps can hold game memory: keep them on this PC", kKeep);
    } else if (!(v.empty() || v == "off" || v == "0" || v == "false")) {
        NXLOG_W("crash", "[diag] minidump = %s: unknown value (off or small), no minidumps", v.c_str());
    }
}

}  // namespace

bool minidump_enabled() {
    std::call_once(g_mode_once, read_mode);
    return g_on;
}

std::string minidump_base(const std::string& report_path, const char* exe_suffix) {
    std::string p = report_path;
    if (p.empty()) {
        char exe[1024] = {};
        const DWORD n = GetModuleFileNameA(nullptr, exe, sizeof exe);
        p.assign(exe, n < sizeof exe ? n : sizeof exe - 1);
    }
    const size_t slash = p.find_last_of("\\/");
    const size_t dot = p.find_last_of('.');
    if (dot != std::string::npos && (slash == std::string::npos || dot > slash)) p.erase(dot);
    if (report_path.empty() && exe_suffix) p += exe_suffix;
    return p;
}

bool minidump_write(const char* base, void* exception_pointers, unsigned long tid, const char* log_tag) {
    if (!base || !*base || !minidump_enabled()) return false;
    bool expected = false;
    if (!g_busy.compare_exchange_strong(expected, true)) {
        NXLOG_E(log_tag ? log_tag : "crash", "minidump: skipped (%s.dmp): another dump is being written or did not finish", base);
        log_flush();
        return false;
    }
    static Job job;   // static: the helper may outlive a wait that timed out
    job = Job{};
    job.base = base;
    job.ep = static_cast<EXCEPTION_POINTERS*>(exception_pointers);
    job.tid = tid ? static_cast<DWORD>(tid) : GetCurrentThreadId();
    bool done = false;
    if (HANDLE th = CreateThread(nullptr, 256 * 1024, write_job, &job, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr)) {
        done = WaitForSingleObject(th, kWriteWaitMs) == WAIT_OBJECT_0;
        CloseHandle(th);
    } else if (!job.ep) {
        write_job(&job);   // no exception to describe: this thread can write it itself
        done = true;
    }
    const char* tag = log_tag ? log_tag : "crash";
    if (!done) NXLOG_E(tag, "minidump: not finished within %lu ms (%s.dmp)", static_cast<unsigned long>(kWriteWaitMs), base);
    else if (job.ok) NXLOG_E(tag, "minidump: written to %s", job.path);
    else NXLOG_E(tag, "minidump: failed (Windows error %lu) for %s.dmp", static_cast<unsigned long>(job.err), base);
    log_flush();
    if (done) g_busy = false;   // a writer still running keeps the flag: no second dump on top of it
    return done && job.ok;
}

}  // namespace nxrt
#endif
