// SPDX-License-Identifier: GPL-3.0-or-later
// The FFmpeg half of the Linux movie player (src/media/movie_ffmpeg_decode.cpp): demux and decode an H.264 + AAC MP4 that the system
// ffmpeg command makes at test time, and check the track facts, the frame count, the NV12 frame size and the PCM sample count.
// Skips (with a message) when the system ffmpeg cannot encode H.264 or when this FFmpeg has no H.264 decoder.
#include <cstring>
#include <string>

#include "../../src/media/ffmpeg_dl.h"
#include "../../src/media/movie_ffmpeg_decode.h"
#include "media_fixture.h"
#include "test_framework.h"
NXTEST_GROUP(media_ffmpeg)

using namespace nxrt::media;
using namespace nxrt::media_test;

namespace {
std::unique_ptr<ff::Source> open_clip() {
    const auto p = make_h264_aac_mp4();
    if (p.empty()) { nxtest::skip("the system ffmpeg has no H.264 encoder (libx264 / libopenh264): no fixture"); return nullptr; }
    std::string err;
    auto s = ff::Source::open(read_file(p), &err);
    if (!s) { CHECK_MSG(false, err); return nullptr; }
    return s;
}
int find_track(const ff::Source& s, ff::Kind k) {
    for (size_t i = 0; i < s.tracks().size(); i++) if (s.tracks()[i].kind == k) return static_cast<int>(i);
    return -1;
}
}  // namespace

NXTEST(tracks_are_described) {
    auto s = open_clip();
    if (!s) return;
    const int v = find_track(*s, ff::Kind::Video), a = find_track(*s, ff::Kind::Audio);
    REQUIRE(v >= 0);
    REQUIRE(a >= 0);
    const ff::TrackInfo& vi = s->tracks()[static_cast<size_t>(v)];
    const ff::TrackInfo& ai = s->tracks()[static_cast<size_t>(a)];
    CHECK_EQ(vi.mime, std::string("video/avc"));
    CHECK_EQ(vi.w, kVideoW);
    CHECK_EQ(vi.h, kVideoH);
    CHECK(vi.fps > 9.9 && vi.fps < 10.1);
    CHECK_EQ(ai.mime, std::string("audio/mp4a-latm"));
    CHECK_EQ(ai.rate, kAudioRate);
    CHECK_EQ(ai.ch, 2);
    CHECK(s->duration_us() > 1'400'000 && s->duration_us() < 1'800'000);
    // the edit lists: the video's first media time is its B-frame delay (0.2 s with libx264, 0 without), the AAC track's is its priming
    // (1024 samples); the offsets bring both to 0, and the ends then agree on the 1.5 s of the movie
    CHECK(vi.offset_us <= 0 && vi.offset_us >= -300'000);
    CHECK(ai.offset_us < 0 && ai.offset_us >= -43'000);
    CHECK(vi.end_us + vi.offset_us > 1'450'000 && vi.end_us + vi.offset_us < 1'550'000);
    CHECK(ai.end_us + ai.offset_us > 1'450'000 && ai.end_us + ai.offset_us < 1'550'000);
}

NXTEST(decodes_video_to_nv12_and_audio_to_pcm) {
    auto s = open_clip();
    if (!s) return;
    if (ff::h264_decoder_name().empty()) { nxtest::skip("this FFmpeg has no H.264 decoder (neither h264 nor libopenh264)"); return; }
    const int v = find_track(*s, ff::Kind::Video), a = find_track(*s, ff::Kind::Audio);
    std::string why;
    REQUIRE(s->select(v, &why) == ff::SelectResult::Ok);
    REQUIRE(s->select(a, &why) == ff::SelectResult::Ok);

    int frames = 0;
    int64_t last_us = -1, first_us = -1;
    const size_t nv12 = static_cast<size_t>(kVideoW) * kVideoH * 3 / 2;
    bool ordered = true, sized = true, picture_ok = true;
    ff::Sample smp;
    while (s->read(v, &smp) == ff::ReadStatus::Ok) {
        if (frames == 0) first_us = smp.us;
        if (smp.us <= last_us) ordered = false;
        last_us = smp.us;
        if (smp.data.size() != nv12 || smp.w != kVideoW || smp.h != kVideoH) sized = false;
        // testsrc is not black: the luma plane carries a picture and the chroma interleave exists
        if (frames == 0) {
            int distinct = 0;
            bool seen[256] = {};
            for (size_t i = 0; i < static_cast<size_t>(kVideoW) * kVideoH; i++) if (!seen[smp.data[i]]) { seen[smp.data[i]] = true; distinct++; }
            picture_ok = distinct > 8;
        }
        frames++;
    }
    CHECK_EQ(frames, kVideoFrames);
    CHECK(ordered);
    CHECK(sized);
    CHECK(picture_ok);
    // raw media times: the first picture sits at the B-frame delay that the edit list cancels
    const int64_t vo = s->tracks()[static_cast<size_t>(v)].offset_us;
    CHECK_EQ(first_us + vo, int64_t{0});
    CHECK(last_us + vo > 1'350'000 && last_us + vo < 1'450'000);   // frame 14 of 10 fps
    CHECK(s->read(v, &smp) == ff::ReadStatus::End);      // and it stays ended

    // audio: the decoder yields the file's AAC frames, priming included (the protocol layer cuts the priming by the edit list):
    // 1.5 s = 72000 samples, plus up to two 1024-sample frames of priming and padding
    size_t bytes = 0;
    int blocks = 0;
    int64_t first_a = -1;
    while (s->read(a, &smp) == ff::ReadStatus::Ok) {
        if (blocks == 0) first_a = smp.us;
        CHECK_EQ(smp.data.size() % 4, size_t{0});         // 2 channels x 16 bits
        bytes += smp.data.size();
        blocks++;
    }
    const size_t samples = bytes / 4;
    CHECK(samples >= static_cast<size_t>(kAudioRate * 3 / 2));
    CHECK(samples <= static_cast<size_t>(kAudioRate * 3 / 2) + 3 * 1024);
    CHECK(blocks > 40);
    CHECK_EQ(first_a, int64_t{0});
}

NXTEST(seek_to_start_replays_the_movie) {
    auto s = open_clip();
    if (!s) return;
    if (ff::h264_decoder_name().empty()) { nxtest::skip("this FFmpeg has no H.264 decoder"); return; }
    const int v = find_track(*s, ff::Kind::Video), a = find_track(*s, ff::Kind::Audio);
    std::string why;
    REQUIRE(s->select(v, &why) == ff::SelectResult::Ok);
    REQUIRE(s->select(a, &why) == ff::SelectResult::Ok);
    ff::Sample smp;
    int n1 = 0;
    while (s->read(v, &smp) == ff::ReadStatus::Ok) n1++;
    CHECK_EQ(n1, kVideoFrames);
    REQUIRE(s->seek(0));
    int n2 = 0;
    int64_t first = -1;
    while (s->read(v, &smp) == ff::ReadStatus::Ok) { if (n2++ == 0) first = smp.us; }
    CHECK_EQ(n2, kVideoFrames);
    CHECK_EQ(first + s->tracks()[static_cast<size_t>(v)].offset_us, int64_t{0});
    size_t bytes = 0;
    while (s->read(a, &smp) == ff::ReadStatus::Ok) bytes += smp.data.size();
    CHECK(bytes / 4 >= static_cast<size_t>(kAudioRate * 3 / 2));   // the audio packets queued before the seek were dropped, not mixed in
    // a seek into the middle starts at a keyframe before it and drops what ends before the target
    const int64_t target = 1'000'000 - s->tracks()[static_cast<size_t>(v)].offset_us;   // presentation 1.0 s on the raw clock
    REQUIRE(s->seek(target));
    int n3 = 0;
    while (s->read(v, &smp) == ff::ReadStatus::Ok) { if (n3 == 0) CHECK(smp.us >= target); n3++; }
    CHECK_EQ(n3, 5);   // frames at 1.0 .. 1.4 s
}

NXTEST(h264_without_a_decoder_is_refused_cleanly) {
    auto s = open_clip();
    if (!s) return;
    const int v = find_track(*s, ff::Kind::Video);
    REQUIRE(v >= 0);
    CHECK(ff::h264_decoder_name(3).empty());              // neither native nor openh264: nothing to use
    ff::set_h264_decoder_skip(3);
    std::string why;
    const ff::SelectResult r = s->select(v, &why);
    ff::set_h264_decoder_skip(0);
    CHECK(r == ff::SelectResult::NoDecoder);
    CHECK(why.find("H.264") != std::string::npos);
    // the audio track still works: only the movie's picture is lost
    const int a = find_track(*s, ff::Kind::Audio);
    CHECK(s->select(a, &why) == ff::SelectResult::Ok);
}

NXTEST(openh264_is_the_fallback) {
    const std::string native = ff::h264_decoder_name(0);
    if (native.empty()) { nxtest::skip("no H.264 decoder in this FFmpeg"); return; }
    const std::string fb = ff::h264_decoder_name(1);   // without the native decoder
    if (native == "h264") {
        CHECK(fb.empty() || fb == "libopenh264");
    } else {
        CHECK_EQ(native, std::string("libopenh264"));
    }
}

NXTEST(not_a_movie_is_an_error) {
    std::vector<uint8_t> junk(4096, 0x5a);
    std::string err;
    auto s = ff::Source::open(junk, &err);
    CHECK(!s);
    CHECK(!err.empty());
}

NXTEST(openh264_decodes_when_the_native_decoder_is_absent) {
    auto s = open_clip();
    if (!s) return;
    if (ff::h264_decoder_name(1) != "libopenh264") { nxtest::skip("no libopenh264 decoder in this FFmpeg"); return; }
    const int v = find_track(*s, ff::Kind::Video);
    ff::set_h264_decoder_skip(1);
    std::string why;
    const ff::SelectResult r = s->select(v, &why);
    ff::set_h264_decoder_skip(0);
    if (r != ff::SelectResult::Ok) { nxtest::skip("libopenh264 is listed but cannot be opened (its library is not installed)"); return; }
    CHECK_EQ(s->decoder_name(v), std::string("libopenh264"));
    int frames = 0;
    ff::Sample smp;
    while (s->read(v, &smp) == ff::ReadStatus::Ok) {
        CHECK_EQ(smp.data.size(), static_cast<size_t>(kVideoW) * kVideoH * 3 / 2);
        frames++;
    }
    CHECK_EQ(frames, kVideoFrames);
}

// The dlopen loader: bogus sonames leave it unavailable with a reason (no crash, repeatable), the default sonames load this system's FFmpeg.
NXTEST(loader_reports_a_missing_library_cleanly) {
    namespace dl = nxrt::media::ffdl;
    dl::Names n = dl::Names::defaults();
    CHECK(n.avcodec.rfind("libavcodec.so.", 0) == 0);
    n.avformat = "libnxrt_no_such_avformat.so.99";
    dl::Loader l;
    std::string why;
    CHECK(!l.load(n, &why));
    CHECK(!l.available());
    CHECK(why.find("libnxrt_no_such_avformat.so.99") != std::string::npos);
    std::string again;
    CHECK(!l.load(dl::Names::defaults(), &again));   // the first result stands
    CHECK_EQ(again, why);
    CHECK(l.api().avcodec_open2 == nullptr);
}

NXTEST(loader_loads_the_system_ffmpeg) {
    namespace dl = nxrt::media::ffdl;
    CHECK_MSG(dl::available(), dl::global().unavailable_reason());
    CHECK(dl::api().avformat_open_input != nullptr);
    CHECK(dl::api().sws_scale != nullptr);
}
