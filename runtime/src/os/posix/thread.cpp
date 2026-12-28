// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os threads on Linux.
#include <sys/syscall.h>
#include <unistd.h>

#include "nxrt/os/thread.h"

namespace nxrt::os {

uint64_t thread_current_id() { return static_cast<uint64_t>(syscall(SYS_gettid)); }

}  // namespace nxrt::os
