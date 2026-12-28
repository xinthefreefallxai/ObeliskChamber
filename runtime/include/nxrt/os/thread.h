// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os threads: so far only the calling thread's system id.
#pragma once
#include <cstdint>

namespace nxrt::os {

uint64_t thread_current_id();

}  // namespace nxrt::os
