// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os processes on Windows: OpenProcess for liveness, a named mutex for the lock.
#include <windows.h>

#include "nxrt/os/proc.h"
#include "win_util.h"

namespace nxrt::os {

uint32_t process_id() { return GetCurrentProcessId(); }

bool process_alive(uint32_t pid) {
    HANDLE p = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!p) return GetLastError() == ERROR_ACCESS_DENIED;
    const bool alive = WaitForSingleObject(p, 0) == WAIT_TIMEOUT;
    CloseHandle(p);
    return alive;
}

struct NamedLock {
    HANDLE m;
};
// A named mutex "nxrt_<name>" shared by every process that asks for the same name.
NamedLock* named_lock_acquire(const std::string& name) {
    const std::wstring w = win::widen("nxrt_" + name);
    HANDLE m = CreateMutexW(nullptr, FALSE, w.c_str());
    if (!m) return nullptr;
    WaitForSingleObject(m, INFINITE);
    return new NamedLock{m};
}
void named_lock_release(NamedLock* l) {
    if (!l) return;
    ReleaseMutex(l->m);
    CloseHandle(l->m);
    delete l;
}

}  // namespace nxrt::os
