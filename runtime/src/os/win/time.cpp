// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os time on Windows: QueryPerformanceCounter and Sleep.
#include <windows.h>

#include "nxrt/os/time.h"

namespace nxrt::os {

uint64_t time_ticks() {
    LARGE_INTEGER l;
    QueryPerformanceCounter(&l);
    return static_cast<uint64_t>(l.QuadPart);
}
uint64_t time_frequency() {
    LARGE_INTEGER l;
    QueryPerformanceFrequency(&l);
    return static_cast<uint64_t>(l.QuadPart);
}
void sleep_for_ms(uint32_t ms) { Sleep(ms); }

}  // namespace nxrt::os
