// SPDX-License-Identifier: GPL-3.0-or-later
// The test program's own operator new and delete, once for all its tests (out_of_memory.h): two files that each bring theirs cannot be linked together.
#include "out_of_memory.h"

#include <cstdlib>
#include <new>

constinit thread_local int nxrt::test::t_until_no_memory = -1;

void* operator new(size_t bytes) {
    if (nxrt::test::t_until_no_memory >= 0 && !nxrt::test::t_until_no_memory--) throw std::bad_alloc();
    if (void* p = std::malloc(bytes ? bytes : 1)) return p;
    throw std::bad_alloc();
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, size_t) noexcept { std::free(p); }
