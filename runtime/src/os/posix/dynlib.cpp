// SPDX-License-Identifier: GPL-3.0-or-later
// nxrt::os dynamic libraries on Linux: dlopen(RTLD_NOW | RTLD_LOCAL) / dlsym / dlclose; dlerror text is kept per thread.
#include <dlfcn.h>

#include "nxrt/os/dynlib.h"

namespace nxrt::os {
namespace {
thread_local std::string t_err;
void note_error() {
    const char* e = dlerror();
    t_err = e ? e : "";
}
}  // namespace

DynLib* dynlib_open(const std::string& path) {
    void* h = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (h) t_err.clear(); else note_error();
    return reinterpret_cast<DynLib*>(h);
}
DynLib* dynlib_open_module(const std::string& path) { return dynlib_open(path); }   // an absolute path has a '/': dlopen takes it as it is
void* dynlib_symbol(DynLib* l, const char* name) {
    dlerror();
    void* p = dlsym(reinterpret_cast<void*>(l), name);
    if (p) t_err.clear(); else note_error();
    return p;
}
void dynlib_close(DynLib* l) {
    if (l) dlclose(reinterpret_cast<void*>(l));
}
std::string dynlib_error() { return t_err; }

}  // namespace nxrt::os
