// SPDX-License-Identifier: GPL-3.0-or-later
// movie::VideoDecoder of the Switch 2 movie library on the host (src/media/movie_vdec.cpp): AV1 through dav1d into the player's CPU frames,
// for a title with game::Info::movie_video_decoder. [media] movies = host (default) | skip (every movie fails to open, core/switch2.cpp).
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace nxrt::media {

// Registers the host decoder and forces main's imports to it. False when off, not such a title, or built without dav1d (NXRT_HAVE_DAV1D).
// Call before the modules are linked; safe to call more than once.
bool install_movie_decoder_hle();

// True once install_movie_decoder_hle() routed the decoder to the host: the game module then puts its player on the CPU-frame path.
bool movie_decoder_enabled();

// Whether a movie of this decoder is on screen: it was opened or gave the player a picture in the last 2 s, and has neither ended nor been
// closed. By time, so a decoder the game leaves open does not count. Any thread, lock-free.
bool movie_playing();

// The state behind movie_playing(), apart for the unit test. Times are steady-clock nanoseconds; `who` is the decoder. The game closes a
// decoder a few frames after its movie, so the end of one that is no longer the latest says nothing about the movie on screen.
class MovieActivity {
public:
    static constexpr int64_t kKeepNs = 2'000'000'000;
    void picture(const void* who, int64_t now_ns) {   // also at the opening
        who_.store(who, std::memory_order_relaxed);
        last_.store(now_ns, std::memory_order_relaxed);
    }
    void ended(const void* who) {
        if (who_.load(std::memory_order_relaxed) == who) last_.store(0, std::memory_order_relaxed);
    }
    bool playing(int64_t now_ns) const {
        const int64_t t = last_.load(std::memory_order_relaxed);
        return t != 0 && now_ns - t < kKeepNs;
    }

private:
    std::atomic<const void*> who_{nullptr};
    std::atomic<int64_t> last_{0};
};

// Packs an 8-bit 4:2:0 planar picture (I420) into tightly packed NV12 at the picture's width (SSE2 on x86-64). Exposed for unit tests.
void i420_to_nv12(uint8_t* dst, uint32_t w, uint32_t h, const uint8_t* py, ptrdiff_t sy, const uint8_t* pu, const uint8_t* pv, ptrdiff_t suv);

}  // namespace nxrt::media
