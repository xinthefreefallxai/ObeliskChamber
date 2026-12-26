// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os processes: this process's id, whether another one still runs, a lock shared between processes,
// the CPU topology, and process-wide affinity and priority.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace nxrt::os {

uint32_t process_id();
bool process_alive(uint32_t pid);       // a process with this id exists (also when it is not ours to inspect)
// A lock shared by every process that uses the same name (a named mutex / a flock on a file in the temp folder). acquire waits for it;
// release unlocks and frees the handle. nullptr when the lock cannot be made (callers go on without it).
struct NamedLock;
NamedLock* named_lock_acquire(const std::string& name);
void named_lock_release(NamedLock*);    // nullptr is allowed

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
// A cross-process try-lock held until the process ends: the core slots of kernel/sched.cpp (Windows: a named mutex "Local\\<name>"; POSIX:
// flock on a file in the runtime directory). 1: acquired, 0: another process holds it, -1: the system refused. *handle receives a token for slot_lock_release.
int slot_lock_try_acquire(const char* name, void** handle);
void slot_lock_release(void* handle);

}  // namespace nxrt::os
