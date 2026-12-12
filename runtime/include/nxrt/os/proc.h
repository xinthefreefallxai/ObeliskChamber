// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os process facts: executable path, memory use (psapi / /proc/self/status), CPU count, process id, environment.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace nxrt::os {

uintptr_t exe_image_base();             // load address of the running executable's image (Windows GetModuleHandle(nullptr); Linux: first PT_LOAD of
                                        // the main program from dl_iterate_phdr). Code of the exe lies at base + a 32-bit offset
std::string exe_path();                 // absolute UTF-8 path of the running executable, empty on failure
struct MemUse {
    uint64_t resident;                  // working set / VmRSS, bytes
    uint64_t peak_resident;             // peak working set / VmHWM, bytes
    uint64_t page_faults;               // cumulative page-fault count
};
bool mem_use(MemUse* out);
// Private committed memory of this process: Windows PrivateUsage (PagefileUsage when a Wine-like host leaves it 0, as memguard.h explains);
// Linux RssAnon + RssShmem of /proc/self/status (anonymous and memfd pages that are resident; file-backed code and data are not counted).
// 0 when the query fails.
uint64_t private_bytes();
// Whole-machine memory: physical RAM and the commit budget (Windows: page file + RAM; Linux: swap + RAM with MemAvailable as available).
struct SystemMem {
    uint64_t ram_total = 0, ram_avail = 0;
    uint64_t commit_total = 0, commit_avail = 0;
};
bool system_memory(SystemMem* out);
// Ends the process at once, running no atexit handlers or destructors (Windows TerminateProcess(GetCurrentProcess(), code), Linux _exit).
[[noreturn]] void process_terminate(int code);
uint32_t cpu_count();                   // logical CPUs this process may run on
uint32_t process_id();
bool getenv_utf8(const char* name, std::string* out);   // false when unset
bool setenv_utf8(const char* name, const char* value);  // overwrites (replaces _putenv_s)

bool unsetenv_utf8(const char* name);                   // true also when it was not set
std::vector<std::string> environment();                 // every variable of the process as "NAME=value" (UTF-8)
std::string temp_dir();                                 // the temporary directory with a trailing separator (GetTempPath / $TMPDIR or /tmp)
void random_bytes(void* out, size_t n); // host entropy (RtlGenRandom / getrandom)


// Added for the save-data volumes (services/fs_volume.cpp).
bool process_alive(uint32_t pid);       // a process with this id exists (also when it is not ours to inspect)
// A lock shared by every process that uses the same name (a named mutex / a flock on a file in the temp folder). acquire waits for it;
// release unlocks and frees the handle. nullptr when the lock cannot be made (callers go on without it).
struct NamedLock;
NamedLock* named_lock_acquire(const std::string& name);
void named_lock_release(NamedLock*);

// Ends the process through the normal exit path after the caller flushed its logs (Windows ExitProcess, which notifies the loaded DLLs;
// Linux _exit, the same as process_terminate): no atexit handlers, no static destructors of threads that still run. The guest's
// svcExitProcess. process_terminate (above) is the one call for "end this process now" everywhere else.
[[noreturn]] void exit_process(int code);

// Where the runtime runs: native Windows, Windows API emulation on Linux (Wine), or a native Linux process.
enum class Host : uint8_t { Windows, Wine, Linux };
Host host_kind();
uint64_t physical_memory_bytes();       // installed RAM (GlobalMemoryStatusEx ullTotalPhys / sysconf), 0 when unknown

// ---- CPU topology and process-wide scheduling (kernel/cpu_limit.cpp, sched.cpp, host_place.cpp) ----
// One physical core: the logical CPUs of its SMT siblings as a bit mask (bit n = logical CPU n, CPUs 0..63 only) and an efficiency
// class (higher is faster: Windows EfficiencyClass; Linux: cores of a hybrid CPU ranked by their maximum frequency, 0 everywhere else).
struct CpuCore {
    uint64_t mask;
    int efficiency;
};
// The physical cores of the first 64 logical CPUs (processor group 0), ordered by lowest CPU. `other_groups` (optional) receives the
// number of cores outside them (Windows: other processor groups; Linux: always 0 with 64 CPUs or fewer). Empty when the system cannot say.
std::vector<CpuCore> cpu_cores(int* other_groups = nullptr);
uint64_t process_affinity();                 // CPUs the process may run on (GetProcessAffinityMask / sched_getaffinity), 0 on failure
// Restricts the process (POSIX: every existing thread; threads created afterwards inherit it) to `cpu_mask`.
bool process_set_affinity(uint64_t cpu_mask);
enum class ProcessPriority : uint8_t { Normal, AboveNormal, High };
// Windows: SetPriorityClass. POSIX: a nice value for the calling thread, inherited by threads created afterwards; raising needs
// privilege (RLIMIT_NICE), so it commonly returns false there.
bool process_set_priority(ProcessPriority p);
// A cross-process try-lock held until the process ends (the core slots of kernel/sched.cpp) (Windows: a named mutex "Local\\<name>"; POSIX: flock on a file in the runtime
// directory). 1: acquired, 0: another process holds it, -1: the system refused. *handle receives a token for slot_lock_release.
int slot_lock_try_acquire(const char* name, void** handle);
void slot_lock_release(void* handle);

}  // namespace nxrt::os
