// SPDX-License-Identifier: GPL-3.0-or-later
// Hands one AV1 movie packet to dav1d and collects the pictures that come out, without draining dav1d's frame pipeline between packets.
#pragma once
#include <cerrno>
#include <dav1d/dav1d.h>

namespace nxrt::media {

// `take(Dav1dPicture&)` owns each picture it gets. Returns 0 or a dav1d error; input left in `in` (in.sz != 0) still belongs to the caller.
//
// A packet can hold several frames, hidden reference frames before the shown one. dav1d stops inside such a packet when an older picture
// becomes ready and keeps the rest. The next dav1d_send_data then answers EAGAIN, and dav1d_get_picture decodes that rest, which may
// bring no picture out: EAGAIN as well. That is progress, not a dead end: dav1d now has room, so the same packet is sent again. Dropping
// it lost one picture per group in movies with two frames in flight, the automatic choice for four decoder threads (#462).
template<class Take>
int send_av1_packet(Dav1dContext* av1, Dav1dData& in, Take take) {
    int error = 0;
    for (int guard = 0; in.sz && guard < 64; ++guard) {
        const int r = dav1d_send_data(av1, &in);
        if (r < 0 && r != DAV1D_ERR(EAGAIN)) return r;
        Dav1dPicture p{};
        const int pr = dav1d_get_picture(av1, &p);   // once per send: a second call in a row would drain the pipeline
        if (pr == 0) take(p);
        else if (pr != DAV1D_ERR(EAGAIN)) error = pr;
    }
    return in.sz ? DAV1D_ERR(EAGAIN) : error;
}

}  // namespace nxrt::media
