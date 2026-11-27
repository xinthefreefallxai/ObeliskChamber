// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os process facts: executable path, memory use (psapi / /proc/self/status), CPU count, process id, environment.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>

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


// Added for the save-data volumes (services/fs_volume.cpp).
bool process_alive(uint32_t pid);       // a process with this id exists (also when it is not ours to inspect)
// A lock shared by every process that uses the same name (a named mutex / a flock on a file in the temp folder). acquire waits for it;
// release unlocks and frees the handle. nullptr when the lock cannot be made (callers go on without it).
[[noreturn]] void terminate_process(int exit_code);   // ends the process at once, no atexit handlers (TerminateProcess(self) / _exit)
struct NamedLock;
NamedLock* named_lock_acquire(const std::string& name);
void named_lock_release(NamedLock*);
}  // namespace nxrt::os
