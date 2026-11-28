// SPDX-License-Identifier: GPL-3.0-or-later
// Test fixtures made at test time by the system `ffmpeg` command (nothing is committed): a short H.264 + AAC MP4, a short AV1 IVF and short VP9 / VP8 IVFs.
// Each helper returns an empty path when the system ffmpeg cannot encode that codec, and the test then skips with a message.
#pragma once
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace nxrt::media_test {

inline bool run(const std::string& cmd, std::string* out = nullptr) {
    FILE* p = popen((cmd + " 2>&1").c_str(), "r");
    if (!p) return false;
    char b[4096];
    std::string o;
    size_t n;
    while ((n = fread(b, 1, sizeof b, p)) > 0) o.append(b, n);
    if (out) *out = o;
    return pclose(p) == 0;
}

// A scratch folder of this test run (removed by the OS temp cleaner; each file is small).
inline std::filesystem::path scratch() {
    static std::filesystem::path d = [] {
        std::string t = (std::filesystem::temp_directory_path() / "nxrt_media_XXXXXX").string();
        std::vector<char> b(t.begin(), t.end());
        b.push_back(0);
        return std::filesystem::path(mkdtemp(b.data()) ? b.data() : "/tmp");
    }();
    return d;
}

inline bool has_encoder(const char* name) {
    std::string o;
    if (!run("ffmpeg -hide_banner -encoders", &o)) return false;
    return o.find(std::string(" ") + name + " ") != std::string::npos;
}

constexpr int kVideoW = 160, kVideoH = 96, kVideoFrames = 15, kAudioRate = 48000, kAudioSeconds = 1;   // 1.5 s of video, 1 s of audio below

// 160x96, 10 fps, 15 frames of H.264 and 1.5 s of 48 kHz stereo AAC. "" when the system ffmpeg has no H.264 encoder.
inline std::filesystem::path make_h264_aac_mp4() {
    const char* enc = has_encoder("libx264") ? "libx264" : has_encoder("libopenh264") ? "libopenh264" : nullptr;
    if (!enc) return {};
    const auto out = scratch() / "clip.mp4";
    const std::string cmd = std::string("ffmpeg -hide_banner -loglevel error -y -f lavfi -i testsrc=size=160x96:rate=10:duration=1.5 "
                                        "-f lavfi -i sine=frequency=440:sample_rate=48000:duration=1.5 -ac 2 -c:v ") + enc +
                            " -pix_fmt yuv420p -g 5 -c:a aac -b:a 64k -t 1.5 '" + out.string() + "'";
    return run(cmd) && std::filesystem::exists(out) ? out : std::filesystem::path();
}

// 64x48, 5 fps, 6 frames of AV1 in an IVF. "" when the system ffmpeg has no AV1 encoder.
inline std::filesystem::path make_av1_ivf() {
    const char* enc = has_encoder("libaom-av1") ? "libaom-av1" : has_encoder("libsvtav1") ? "libsvtav1" : has_encoder("librav1e") ? "librav1e" : nullptr;
    if (!enc) return {};
    const auto out = scratch() / "clip.ivf";
    const std::string extra = std::string(enc) == "libaom-av1" ? " -cpu-used 8 -crf 40 -b:v 0" : "";
    const std::string cmd = std::string("ffmpeg -hide_banner -loglevel error -y -f lavfi -i testsrc=size=64x48:rate=5:duration=1.2 -frames:v 6 -c:v ") + enc + extra +
                            " -pix_fmt yuv420p -f ivf '" + out.string() + "'";
    return run(cmd) && std::filesystem::exists(out) ? out : std::filesystem::path();
}

// 64x48, 10 fps, 8 frames of VP9 (`vp9`) or VP8 (`vp8`) in an IVF, made with the system ffmpeg's libvpx encoder. "" when it has none.
inline std::filesystem::path make_vpx_ivf(const std::string& codec) {
    const std::string enc = codec == "vp9" ? "libvpx-vp9" : "libvpx";
    if (!has_encoder(enc.c_str())) return {};
    const auto out = scratch() / ("clip_" + codec + ".ivf");
    const std::string cmd = "ffmpeg -hide_banner -loglevel error -y -f lavfi -i testsrc=size=64x48:rate=10:duration=0.8 -frames:v 8 -c:v " + enc +
                            " -pix_fmt yuv420p -g 4 -f ivf '" + out.string() + "'";
    return run(cmd) && std::filesystem::exists(out) ? out : std::filesystem::path();
}

inline std::vector<uint8_t> read_file(const std::filesystem::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(f), {});
}

}  // namespace nxrt::media_test
