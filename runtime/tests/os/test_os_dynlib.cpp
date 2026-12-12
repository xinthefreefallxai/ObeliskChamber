// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os dynamic libraries: open the math library, look up cos, failure reporting.
#include <cmath>

#include "nxrt/os/dynlib.h"
#include "test_framework.h"
NXTEST_GROUP(os_dynlib)

using namespace nxrt::os;

NXTEST(open_libm_and_find_cos) {
#ifdef _WIN32
    DynLib* l = dynlib_open("ucrtbase.dll");
#else
    DynLib* l = dynlib_open("libm.so.6");
#endif
    REQUIRE(l != nullptr);
    auto cosf_ = reinterpret_cast<double (*)(double)>(dynlib_symbol(l, "cos"));
    REQUIRE(cosf_ != nullptr);
    CHECK(std::fabs(cosf_(0.0) - 1.0) < 1e-12);
    CHECK(dynlib_symbol(l, "nxrt_no_such_symbol") == nullptr);
    CHECK(!dynlib_error().empty());
    dynlib_close(l);
}

NXTEST(missing_library) {
    CHECK(dynlib_open("nxrt_no_such_library.so.0") == nullptr);
    CHECK(!dynlib_error().empty());
}
