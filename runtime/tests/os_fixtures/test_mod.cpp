// SPDX-License-Identifier: GPL-3.0-or-later
// A minimal code mod (nxrt/mod_api.h) for the nxrt::os tests: a shared object that exports nxmod_init and nxmod_early with NXMOD_EXPORT and
// nothing else (the test builds it with -fvisibility=hidden, so a missing export macro shows as a missing symbol). nxmod_init logs through
// the api table it is given and returns the number the api's version is, minus the version the test passes in mod_dir.
#include <cstdlib>

#include "nxrt/mod_api.h"

namespace {
int helper_not_exported(int x) { return x + 1; }   // hidden: dynlib_symbol must not find it
}  // namespace

extern "C" NXMOD_EXPORT int nxmod_init(const NxModApi* api, const char* mod_dir) {
    if (!api || api->size < sizeof(NxModApi)) return 100;
    api->log(api, 2, "test mod started");
    const int expect = mod_dir ? std::atoi(mod_dir) : 0;
    return helper_not_exported(static_cast<int>(api->version)) - 1 - expect;
}

extern "C" NXMOD_EXPORT int nxmod_early(const NxModApi* api, const char*) {
    return api ? 0 : 1;
}
