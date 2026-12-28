// SPDX-License-Identifier: GPL-3.0-or-later
// The made-up reader fixtures throughout the graphics test executable use the older layout unless a test selects another.
#include "ObeliskChamber_build.h"
#include "ObeliskChamber_own_reader.h"

namespace nxrt::games::ObeliskChamber {
namespace {
const struct ReaderBuild {
    ReaderBuild() { g_build.own = own_table("DB93B0125F4850601D61C3EDDE012F8EB2ECFE77", own_read::kMain); }
} reader_build;
}  // namespace
}  // namespace nxrt::games::ObeliskChamber
