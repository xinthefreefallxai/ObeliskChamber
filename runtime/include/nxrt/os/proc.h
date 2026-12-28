// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os processes: this process's id, whether another one still runs, and a lock shared between processes.
#pragma once
#include <cstdint>
#include <string>

namespace nxrt::os {

uint32_t process_id();
bool process_alive(uint32_t pid);       // a process with this id exists (also when it is not ours to inspect)
// A lock shared by every process that uses the same name (a named mutex / a flock on a file in the temp folder). acquire waits for it;
// release unlocks and frees the handle. nullptr when the lock cannot be made (callers go on without it).
struct NamedLock;
NamedLock* named_lock_acquire(const std::string& name);
void named_lock_release(NamedLock*);    // nullptr is allowed

}  // namespace nxrt::os
