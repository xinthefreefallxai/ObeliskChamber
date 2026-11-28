// SPDX-License-Identifier: GPL-3.0-or-later
// Linux build without the FFmpeg movie backend (NXRT_FFMPEG=OFF, e.g. the Zig release runtime before the dlopen backend lands): the two
// entry points of include/nxrt/movie.h that the runtime calls, answering "no movies". The library of subsdk0 keeps handling movie::.
#include "nxrt/movie.h"

namespace nxrt::media {

bool install_movie_hle() { return false; }
const char* const* movie_import_names(size_t* count) {
    if (count) *count = 0;
    return nullptr;
}
MovieStats movie_stats() { return {}; }

}  // namespace nxrt::media
