// SPDX-License-Identifier: GPL-3.0-or-later
// The FFmpeg half of the Linux movie player (movie_ffmpeg.cpp): a demuxer + decoder over one MP4 held in memory, with no knowledge of the
// game's movie:: protocol. It answers what Media Foundation's source reader answers for movie_mf.cpp: the tracks of the file in native
// terms, then one *decoded* sample per read of a selected track (video: a packed NV12 picture, audio: interleaved 16-bit PCM) with its time
// in microseconds on the container's own clock, which is the clock the source reader runs. The edit lists of an MP4 are reported per track
// (TrackInfo::offset_us, read off the boxes as movie_mf.cpp does) and left to the protocol layer to apply: the demuxer is opened with its
// own edit-list handling off (`ignore_editlist`), so the timestamps are the raw media times and the AAC decoder keeps its priming samples.
//
// No ffmpeg header is needed to include this file. Not thread safe: one caller at a time per Source (the protocol layer holds reader_mu).
// No logging either: failures come back as text for the caller to log.
#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace nxrt::media::ff {

enum class Kind { Video, Audio, Other };

struct TrackInfo {
    Kind kind = Kind::Other;
    std::string mime;                 // the Android-style MIME the game's track configuration carries ("video/avc", "audio/mp4a-latm", ...)
    int w = 0, h = 0;                 // video
    double fps = 0;
    int colorspace = 2;               // video: 0 BT.601 limited, 1 BT.601 full, 2 BT.709 limited, 3 BT.709 full (unknown: BT.709 limited)
    int rate = 0, ch = 0;             // audio, as decoded to PCM
    int bitrate = 0;                  // bits per second, 0 when the container does not say
    int64_t offset_us = 0;            // MP4 edit list: presentation time of media time 0 (negative: the track's first media time is cut, as with
                                      // AAC priming; positive: the track starts later). The samples' `us` do not include it.
    int64_t end_us = 0;               // end of the track's media on the container's clock, 0 when unknown
};

struct Sample {
    int64_t us = 0;                   // presentation time on the container's clock (no edit list), microseconds
    int w = 0, h = 0;                 // video: the picture's size
    std::vector<uint8_t> data;        // video: NV12 packed at the picture's width (w*h luma, then (h+1)/2 rows of w interleaved chroma);
                                      // audio: s16 interleaved at the track's rate and channel count
};

enum class ReadStatus { Ok, End, Error };
enum class SelectResult { Ok, NoDecoder, Failed };

class Source {
public:
    // `data` is the whole file. Null with `err` set when it is not a media file FFmpeg can read.
    static std::unique_ptr<Source> open(std::vector<uint8_t> data, std::string* err);
    ~Source();
    Source(const Source&) = delete;
    Source& operator=(const Source&) = delete;

    int64_t duration_us() const;                      // 0 when unknown
    const std::vector<TrackInfo>& tracks() const;     // in the order of the file's streams; updated by select()

    // Opens the decoder of a track and (for audio) the PCM conversion. `why` gets the reason on failure; NoDecoder: FFmpeg has no decoder
    // for this codec (distro builds leave H.264 out of libavcodec; libopenh264 is the fallback, see h264_decoder_name()).
    SelectResult select(int track, std::string* why);
    void deselect(int track);
    ReadStatus read(int track, Sample* out);          // the next decoded sample of a selected track
    bool seek(int64_t us);                            // every track restarts at the keyframe before `us`; earlier video is dropped
    std::string decoder_name(int track) const;        // the decoder select() opened ("" when not selected), for the log

private:
    struct Impl;
    explicit Source(std::unique_ptr<Impl> i);
    std::unique_ptr<Impl> impl_;
};

// The H.264 decoder the player uses: FFmpeg's native "h264", else "libopenh264", else "" (no H.264 on this system). `skip` bit 0 / bit 1
// pretend the native / the openh264 decoder is absent (tests).
std::string h264_decoder_name(unsigned skip = 0);
// Tests only: makes select() behave as if h264_decoder_name(skip) were the whole truth. 0 (default) leaves the decoders as they are.
void set_h264_decoder_skip(unsigned skip);

}  // namespace nxrt::media::ff
