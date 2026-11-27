// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os process facts: executable path, memory use (psapi / /proc/self/status), CPU count, process id, environment.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>

namespace nxrt::os {

std::string exe_path();                 // absolute UTF-8 path of the running executable, empty on failure
struct MemUse {
    uint64_t resident;                  // working set / VmRSS, bytes
    uint64_t peak_resident;             // peak working set / VmHWM, bytes
    uint64_t page_faults;               // cumulative page-fault count
};
bool mem_use(MemUse* out);
uint32_t cpu_count();                   // logical CPUs this process may run on
uint32_t process_id();
bool getenv_utf8(const char* name, std::string* out);   // false when unset
bool setenv_utf8(const char* name, const char* value);  // overwrites (replaces _putenv_s)

bool unsetenv_utf8(const char* name);                   // true also when it was not set
std::string temp_dir();                                 // the temporary directory with a trailing separator (GetTempPath / $TMPDIR or /tmp)
[[noreturn]] void exit_now(int code);   // ends the process at once, no atexit handlers or static destructors (TerminateProcess(self) / _exit)
void random_bytes(void* out, size_t n); // host entropy (RtlGenRandom / getrandom)

}  // namespace nxrt::os
