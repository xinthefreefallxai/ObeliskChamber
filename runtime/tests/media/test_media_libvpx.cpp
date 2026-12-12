// SPDX-License-Identifier: GPL-3.0-or-later
// libvpx as the Linux build has it (v1.16.0, static, built from the sources runtime/scripts/fetch_libvpx.sh fetches; host VP9/VP8 decoders
// of src/media/video_codec.cpp): decodes short VP9 and VP8 IVFs made at test time by the system ffmpeg command and checks the frame count,
// the size and that the pictures are not flat. Skips with a message when the system ffmpeg has no libvpx encoder.
#include <cstring>
#include <string>

#include <vpx/vp8dx.h>
#include <vpx/vpx_decoder.h>

#include "media_fixture.h"
#include "test_framework.h"
NXTEST_GROUP(media_libvpx)

using namespace nxrt::media_test;

namespace {
void decode_ivf(const char* codec, const char* fourcc, const vpx_codec_iface_t* iface) {
    const auto p = make_vpx_ivf(codec);
    if (p.empty()) { nxtest::skip((std::string("the system ffmpeg has no libvpx encoder for ") + codec + ": no fixture").c_str()); return; }
    const std::vector<uint8_t> f = read_file(p);
    REQUIRE(f.size() > 32);
    CHECK(std::memcmp(f.data(), "DKIF", 4) == 0);
    CHECK(std::memcmp(f.data() + 8, fourcc, 4) == 0);
    const size_t hdr = f[6] | (f[7] << 8);

    vpx_codec_ctx_t ctx{};
    vpx_codec_dec_cfg_t cfg{};
    cfg.threads = 1;
    REQUIRE(vpx_codec_dec_init(&ctx, iface, &cfg, 0) == VPX_CODEC_OK);

    int pictures = 0, bad = 0;
    for (size_t off = hdr; off + 12 <= f.size();) {
        const size_t sz = f[off] | (f[off + 1] << 8) | (f[off + 2] << 16) | (static_cast<size_t>(f[off + 3]) << 24);
        off += 12;   // frame header: size u32, pts u64
        if (off + sz > f.size()) { bad++; break; }
        if (vpx_codec_decode(&ctx, f.data() + off, static_cast<unsigned>(sz), nullptr, 0) != VPX_CODEC_OK) { bad++; break; }
        off += sz;
        vpx_codec_iter_t it = nullptr;
        while (const vpx_image_t* img = vpx_codec_get_frame(&ctx, &it)) {
            if (img->d_w != 64 || img->d_h != 48 || img->fmt != VPX_IMG_FMT_I420) bad++;
            int distinct = 0;
            bool seen[256] = {};
            for (unsigned y = 0; y < img->d_h; y++) {
                const uint8_t* row = img->planes[0] + static_cast<ptrdiff_t>(y) * img->stride[0];
                for (unsigned x = 0; x < img->d_w; x++) if (!seen[row[x]]) { seen[row[x]] = true; distinct++; }
            }
            if (distinct < 4) bad++;
            pictures++;
        }
    }
    vpx_codec_destroy(&ctx);
    CHECK_EQ(pictures, 8);
    CHECK_EQ(bad, 0);
}
}  // namespace

NXTEST(decodes_a_vp9_ivf) { decode_ivf("vp9", "VP90", vpx_codec_vp9_dx()); }
NXTEST(decodes_a_vp8_ivf) { decode_ivf("vp8", "VP80", vpx_codec_vp8_dx()); }
