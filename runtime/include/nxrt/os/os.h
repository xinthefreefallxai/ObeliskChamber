// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os: the portability layer under the runtime: one header per area, a Windows implementation in src/os/win and a POSIX one in
// src/os/posix. Paths cross it as UTF-8 std::string; no platform types appear in these headers. lock.h is not here (it needs <windows.h>).
#pragma once
#include "nxrt/os/fault.h"
#include "nxrt/os/file.h"
#include "nxrt/os/futex.h"
#include "nxrt/os/proc.h"
#include "nxrt/os/thread.h"
#include "nxrt/os/time.h"
#include "nxrt/os/vm.h"
