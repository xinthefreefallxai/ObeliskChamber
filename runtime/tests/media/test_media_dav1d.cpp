// SPDX-License-Identifier: GPL-3.0-or-later
// dav1d as the Switch 2 movie player builds it (third_party/dav1d, with its x86-64 assembly when NXRT_DAV1D_ASM): decodes a short AV1
// IVF made at test time by the system ffmpeg command. Skips with a message when the system ffmpeg has no AV1 encoder.
#include <cstring>
#include <string>

#include <dav1d/dav1d.h>

#include "media_fixture.h"
#include "test_framework.h"
NXTEST_GROUP(media_dav1d)

using namespace nxrt::media_test;

NXTEST(decodes_an_av1_ivf) {
    const auto p = make_av1_ivf();
    if (p.empty()) { nxtest::skip("the system ffmpeg has no AV1 encoder (libaom-av1 / libsvtav1 / librav1e): no fixture"); return; }
    const std::vector<uint8_t> f = read_file(p);
    REQUIRE(f.size() > 32);
    CHECK(std::memcmp(f.data(), "DKIF", 4) == 0);
    CHECK(std::memcmp(f.data() + 8, "AV01", 4) == 0);
    const uint32_t hdr = f[6] | (f[7] << 8);

    Dav1dSettings s;
    dav1d_default_settings(&s);
    s.n_threads = 2;
    s.max_frame_delay = 1;
    Dav1dContext* ctx = nullptr;
    REQUIRE(dav1d_open(&ctx, &s) == 0);

    int pictures = 0, bad = 0;
    auto take = [&] {
        Dav1dPicture pic{};
        for (;;) {
            const int r = dav1d_get_picture(ctx, &pic);
            if (r == DAV1D_ERR(EAGAIN)) return;
            if (r < 0) { bad++; return; }
            if (pic.p.w != 64 || pic.p.h != 48 || pic.p.layout != DAV1D_PIXEL_LAYOUT_I420 || pic.p.bpc != 8) bad++;
            // the picture is real (testsrc is not flat) and the planes are addressable
            int distinct = 0;
            bool seen[256] = {};
            for (int y = 0; y < pic.p.h; y++) {
                const uint8_t* row = static_cast<const uint8_t*>(pic.data[0]) + static_cast<ptrdiff_t>(y) * pic.stride[0];
                for (int x = 0; x < pic.p.w; x++) if (!seen[row[x]]) { seen[row[x]] = true; distinct++; }
            }
            if (distinct < 4) bad++;
            pictures++;
            dav1d_picture_unref(&pic);
        }
    };
    size_t off = hdr;
    int packets = 0;
    while (off + 12 <= f.size()) {
        const uint32_t sz = f[off] | (f[off + 1] << 8) | (f[off + 2] << 16) | (static_cast<uint32_t>(f[off + 3]) << 24);
        off += 12;
        REQUIRE(off + sz <= f.size());
        Dav1dData d{};
        uint8_t* b = dav1d_data_create(&d, sz);
        REQUIRE(b != nullptr);
        std::memcpy(b, f.data() + off, sz);
        off += sz;
        packets++;
        while (d.sz > 0) {
            const int r = dav1d_send_data(ctx, &d);
            if (r < 0 && r != DAV1D_ERR(EAGAIN)) { bad++; break; }
            take();
        }
        dav1d_data_unref(&d);
        take();
    }
    take();
    // a final drain: pictures still held by the frame-delay pipeline
    for (int i = 0; i < 4; i++) take();
    dav1d_close(&ctx);
    CHECK_EQ(packets, 6);
    CHECK_EQ(pictures, 6);
    CHECK_EQ(bad, 0);
    std::printf("    dav1d %s, %s\n", dav1d_version(),
#if NXRT_DAV1D_ASM_BUILT
                "x86-64 assembly"
#else
                "C only"
#endif
    );
}
