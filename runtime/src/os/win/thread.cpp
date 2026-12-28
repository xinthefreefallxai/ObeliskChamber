// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os threads on Windows.
#include <windows.h>

#include "nxrt/os/thread.h"

namespace nxrt::os {

uint64_t thread_current_id() { return GetCurrentThreadId(); }

}  // namespace nxrt::os
