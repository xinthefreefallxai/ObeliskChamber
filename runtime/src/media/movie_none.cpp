// SPDX-License-Identifier: GPL-3.0-or-later
// The movie player's entry points (include/nxrt/movie.h) for a Linux build without the FFmpeg backend (-DNXRT_FFMPEG=OFF): nothing is
// installed, so a Switch 1 game's movie:: library stays in the lifted code. Switch 2 games never used this player (their movies run on
// the host decoders of video_codec.cpp).
#include "nxrt/movie.h"

namespace nxrt::media {

bool install_movie_hle() { return false; }
const char* const* movie_import_names(size_t* count) {
    if (count) *count = 0;
    return nullptr;
}
MovieStats movie_stats() { return {}; }

}  // namespace nxrt::media
