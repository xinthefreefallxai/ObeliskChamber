// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// Resolve the current host object only after checking the guest header.
#include "nvn_core.h"
#include "nxrt/memory.h"
#include <cstdint>

namespace nxrt::nvn::be::graph_recording {
template<class T>
T* current(uint64_t address) {
    if (!address || address % alignof(GuestHeader) || address > UINT64_MAX - sizeof(GuestHeader) ||
        !mem::RecordingPages::current().readable(address, sizeof(GuestHeader))) return nullptr;
    return host_of<T>(reinterpret_cast<const void*>(address));
}
} // namespace nxrt::nvn::be::graph_recording
