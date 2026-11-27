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
uint32_t cpu_count();                   // logical CPUs this process may run on
uint32_t process_id();
bool getenv_utf8(const char* name, std::string* out);   // false when unset
bool setenv_utf8(const char* name, const char* value);  // overwrites (replaces _putenv_s)

}  // namespace nxrt::os
