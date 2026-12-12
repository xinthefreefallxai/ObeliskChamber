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

// A module at an absolute UTF-8 path that brings its own dependencies (a code mod): Windows LoadLibraryExW with LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR |
// LOAD_LIBRARY_SEARCH_DEFAULT_DIRS (the module's folder is searched for its DLLs, the current folder is not); Linux dlopen(RTLD_NOW |
// RTLD_LOCAL) of that path (a module finds its libraries through its own RPATH, e.g. $ORIGIN). nullptr on failure; see dynlib_error.
DynLib* dynlib_open_module(const std::string& absolute_path);
}  // namespace nxrt::os
