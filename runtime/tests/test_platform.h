// SPDX-License-Identifier: GPL-3.0-or-later
// Small portability helpers for the test sources: what a test used to call from windows.h (Sleep, GetCurrentThreadId, GetTempPath, ...)
// goes through nxrt::os here, so the same source builds on Windows and Linux. Tests whose subject is Windows-only (structured exceptions,
// Wine, Windows path forms) are guarded per case with NXTEST_WINDOWS_ONLY, which skips the case on Linux with a message.
#pragma once
#include <cstddef>
#include <cstdint>
#include <new>
#include <string>

#include "nxrt/os/os.h"
#include "test_framework.h"

namespace nxtest {

inline void sleep_ms(uint32_t ms) { nxrt::os::sleep_for_ms(ms); }
inline uint64_t thread_id() { return nxrt::os::thread_current_id(); }
inline uint32_t process_id() { return nxrt::os::process_id(); }
inline void yield_thread() { nxrt::os::thread_yield(); }
// temporary directory with a trailing separator (GetTempPath)
inline std::string temp_dir() { return nxrt::os::temp_dir(); }

// a 16-byte aligned block (_aligned_malloc / _aligned_free)
inline void* aligned_alloc16(size_t n) { return ::operator new(n, std::align_val_t{16}); }
inline void aligned_free16(void* p) { ::operator delete(p, std::align_val_t{16}); }

// put an environment variable in the test process (SetEnvironmentVariableA / _putenv_s); a null or empty value removes it
inline void set_env(const char* name, const char* value) {
    if (value && *value) nxrt::os::setenv_utf8(name, value);
    else nxrt::os::unsetenv_utf8(name);
}

#ifdef _WIN32
inline constexpr bool kWindowsHost = true;
#else
inline constexpr bool kWindowsHost = false;
#endif

}  // namespace nxtest

// First statement of a case whose subject is Windows-only: on Linux the case reports SKIP and returns.
#ifdef _WIN32
#define NXTEST_WINDOWS_ONLY(why) \
    do {                         \
    } while (0)
#else
#define NXTEST_WINDOWS_ONLY(why) \
    do {                         \
        ::nxtest::skip("Windows only: " why); \
        return;                  \
    } while (0)
#endif
