// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os dynamic libraries: LoadLibrary / dlopen with UTF-8 paths or bare names (searched by the platform loader).
#pragma once
#include <string>

namespace nxrt::os {

struct DynLib;
DynLib* dynlib_open(const std::string& path_or_name);   // nullptr on failure; see dynlib_error
void* dynlib_symbol(DynLib*, const char* name);          // nullptr when absent
void dynlib_close(DynLib*);
std::string dynlib_error();                              // the last failure of the calling thread, empty when none

}  // namespace nxrt::os
