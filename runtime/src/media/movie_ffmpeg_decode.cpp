// SPDX-License-Identifier: GPL-3.0-or-later
// libavformat + libavcodec + libswresample (+ libswscale for the odd pixel format) behind movie_ffmpeg_decode.h. See that header.
//
// Design notes:
//  - The file is read through a memory AVIOContext over the vector the caller hands over.
//  - Packets are demuxed on demand into one queue per *selected* track (packets of other tracks are dropped), so reading the audio track
//    never loses the video packets that sit between its samples, as Media Foundation's source reader does not either.
//  - Video comes out as packed NV12 at the picture's width: YUV420P is interleaved, NV12 is copied row by row, anything else goes through
//    libswscale. Audio is converted to interleaved s16 at the track's rate and channel count (the game's decoder output format).
//  - The H.264 decoder is FFmpeg's native one, else libopenh264. Fedora's `-free` libavcodec has no native H.264; RPM Fusion's
//    `libavcodec-freeworld` provides it at run time under the same ABI.
//  - A corrupt packet is skipped, not fatal (INVALIDDATA); any other decoder error ends the track.
#include "movie_ffmpeg_decode.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <deque>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/dict.h>
#include <libavutil/error.h>
#include <libavutil/imgutils.h>
#include <libavutil/mathematics.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

namespace nxrt::media::ff {
namespace {

std::atomic<unsigned> g_h264_skip{0};

std::string av_err(int e) {
    char b[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(e, b, sizeof b);
    return b;
}

const AVCodec* find_h264(unsigned skip) {
    if (!(skip & 1))
        if (const AVCodec* c = avcodec_find_decoder_by_name("h264")) return c;
    if (!(skip & 2))
        if (const AVCodec* c = avcodec_find_decoder_by_name("libopenh264")) return c;
    return nullptr;
}

const char* video_mime(AVCodecID id) {
    switch (id) {
        case AV_CODEC_ID_H264: return "video/avc";
        case AV_CODEC_ID_HEVC: return "video/hevc";
        case AV_CODEC_ID_VP9: return "video/x-vnd.on2.vp9";
        case AV_CODEC_ID_VP8: return "video/x-vnd.on2.vp8";
        default: return "video/unknown";
    }
}
const char* audio_mime(AVCodecID id) {
    switch (id) {
        case AV_CODEC_ID_AAC: return "audio/mp4a-latm";
        case AV_CODEC_ID_MP3: return "audio/mpeg";
        case AV_CODEC_ID_OPUS: return "audio/opus";
        case AV_CODEC_ID_VORBIS: return "audio/vorbis";
        default: return "audio/unknown";
    }
}

int64_t to_us(int64_t ts, AVRational tb) { return av_rescale_q(ts, tb, AVRational{1, 1000000}); }

// ---- the memory AVIO ------------------------------------------------------------------------------------------------------------
struct MemIo {
    const uint8_t* d = nullptr;
    size_t n = 0, pos = 0;
};
int mem_read(void* opaque, uint8_t* buf, int size) {
    MemIo* m = static_cast<MemIo*>(opaque);
    if (m->pos >= m->n) return AVERROR_EOF;
    const size_t k = std::min<size_t>(static_cast<size_t>(size), m->n - m->pos);
    std::memcpy(buf, m->d + m->pos, k);
    m->pos += k;
    return static_cast<int>(k);
}
int64_t mem_seek(void* opaque, int64_t off, int whence) {
    MemIo* m = static_cast<MemIo*>(opaque);
    if (whence & AVSEEK_SIZE) return static_cast<int64_t>(m->n);
    int64_t base = 0;
    switch (whence & ~AVSEEK_FORCE) {
        case SEEK_SET: base = 0; break;
        case SEEK_CUR: base = static_cast<int64_t>(m->pos); break;
        case SEEK_END: base = static_cast<int64_t>(m->n); break;
        default: return -1;
    }
    const int64_t p = base + off;
    if (p < 0 || p > static_cast<int64_t>(m->n)) return -1;
    m->pos = static_cast<size_t>(p);
    return p;
}

// ---- the MP4 box walk: edit lists ----------------------------------------------------------------------------------------------
// The same walk as movie_mf.cpp's (that file's Mp4Walker), kept to what the edit list says about a track's start.
struct Mp4Track {
    uint32_t handler = 0;           // 'vide' / 'soun'
    uint32_t timescale = 0;
    int64_t delay_us = 0;           // leading empty edits: the track starts this much later
    int64_t media_time = 0;         // start of the first real edit, in the track's time scale
    bool has_edit = false;
    int64_t offset_us() const { return delay_us - (timescale ? media_time * 1000000 / static_cast<int64_t>(timescale) : 0); }
};
uint32_t be32(const uint8_t* p) { return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3]; }
uint64_t be64(const uint8_t* p) { return (uint64_t(be32(p)) << 32) | be32(p + 4); }
constexpr uint32_t fcc(char a, char b, char c, char d) { return (uint32_t(uint8_t(a)) << 24) | (uint32_t(uint8_t(b)) << 16) | (uint32_t(uint8_t(c)) << 8) | uint8_t(d); }

struct Mp4Walker {
    const uint8_t* d;
    size_t n;
    uint32_t movie_ts = 1000;
    std::vector<Mp4Track> tracks;

    void walk(size_t off, size_t end, int trak) {
        while (off + 8 <= end) {
            uint64_t sz = be32(d + off);
            const uint32_t type = be32(d + off + 4);
            size_t hdr = 8;
            if (sz == 1 && off + 16 <= end) { sz = be64(d + off + 8); hdr = 16; }
            else if (sz == 0) sz = end - off;
            if (sz < hdr || off + sz > end) return;
            const uint8_t* body = d + off + hdr;
            const size_t blen = static_cast<size_t>(sz - hdr);
            if (type == fcc('m', 'o', 'o', 'v') || type == fcc('e', 'd', 't', 's') || type == fcc('m', 'd', 'i', 'a')) {
                walk(off + hdr, off + static_cast<size_t>(sz), trak);
            } else if (type == fcc('t', 'r', 'a', 'k')) {
                tracks.emplace_back();
                walk(off + hdr, off + static_cast<size_t>(sz), static_cast<int>(tracks.size()) - 1);
            } else if (type == fcc('m', 'v', 'h', 'd') && blen >= 20) {
                movie_ts = body[0] == 1 ? (blen >= 24 ? be32(body + 20) : 1000) : be32(body + 12);
            } else if (type == fcc('m', 'd', 'h', 'd') && trak >= 0 && blen >= 20) {
                tracks[static_cast<size_t>(trak)].timescale = body[0] == 1 ? (blen >= 24 ? be32(body + 20) : 0) : be32(body + 12);
            } else if (type == fcc('h', 'd', 'l', 'r') && trak >= 0 && blen >= 12) {
                tracks[static_cast<size_t>(trak)].handler = be32(body + 8);
            } else if (type == fcc('e', 'l', 's', 't') && trak >= 0 && blen >= 8) {
                const uint32_t cnt = be32(body + 4);
                const bool v1 = body[0] == 1;
                const size_t esz = v1 ? 20 : 12;
                int64_t delay = 0, media = 0;
                bool got = false;
                for (uint32_t k = 0; k < cnt && 8 + (k + 1) * esz <= blen && !got; k++) {
                    const uint8_t* e = body + 8 + k * esz;
                    const int64_t seg = v1 ? static_cast<int64_t>(be64(e)) : be32(e);
                    const int64_t mt = v1 ? static_cast<int64_t>(be64(e + 8)) : static_cast<int32_t>(be32(e + 4));
                    if (mt == -1) delay += seg * 1000000 / std::max<uint32_t>(movie_ts, 1);   // an empty edit: the track starts later
                    else { media = mt; got = true; }
                }
                Mp4Track& t = tracks[static_cast<size_t>(trak)];
                t.has_edit = true;
                t.delay_us = delay;
                t.media_time = media;
            }
            off += static_cast<size_t>(sz);
        }
    }
};

}  // namespace

struct TrackState {
    AVStream* st = nullptr;
    AVCodecContext* dec = nullptr;
    std::string dec_name;
    bool selected = false, eof_sent = false, ended = false;
    std::deque<AVPacket*> pkts;
    AVFrame* frame = nullptr;
    SwrContext* swr = nullptr;
    SwsContext* sws = nullptr;
    int sws_w = 0, sws_h = 0, sws_fmt = -1;
    int64_t floor_us = INT64_MIN;     // after a seek: samples that end before this are dropped
    int64_t next_us = INT64_MIN;      // the time a sample without a timestamp gets (the one before plus its length)
};

struct Source::Impl {
    std::vector<uint8_t> data;
    MemIo io;
    AVFormatContext* fmt = nullptr;
    AVIOContext* avio = nullptr;
    AVPacket* pkt = nullptr;
    bool demux_eof = false;
    std::vector<TrackInfo> tracks;
    std::vector<TrackState> ts;
    int64_t duration_us = 0;

    ~Impl() {
        for (TrackState& t : ts) release(t);
        if (pkt) av_packet_free(&pkt);
        if (fmt) avformat_close_input(&fmt);   // also frees fmt; the custom AVIO stays ours
        if (avio) {
            av_freep(&avio->buffer);
            avio_context_free(&avio);
        }
    }

    static void release(TrackState& t) {
        for (AVPacket* p : t.pkts) av_packet_free(&p);
        t.pkts.clear();
        if (t.frame) av_frame_free(&t.frame);
        if (t.swr) swr_free(&t.swr);
        if (t.sws) { sws_freeContext(t.sws); t.sws = nullptr; }
        if (t.dec) avcodec_free_context(&t.dec);
        t.selected = false;
    }

    // Moves packets from the file into the queues of the selected tracks until `want` has one or the file ends.
    void demux_for(int want) {
        while (ts[static_cast<size_t>(want)].pkts.empty() && !demux_eof) {
            const int r = av_read_frame(fmt, pkt);
            if (r < 0) { demux_eof = true; break; }
            const size_t i = static_cast<size_t>(pkt->stream_index);
            if (i < ts.size() && ts[i].selected) {
                ts[i].pkts.push_back(av_packet_clone(pkt));
            }
            av_packet_unref(pkt);
        }
    }

    // Video picture of the decoder -> packed NV12.
    bool video_out(TrackState& t, const AVFrame* f, Sample* out) {
        const int w = f->width, h = f->height;
        if (w <= 0 || h <= 0) return false;
        const size_t ysize = static_cast<size_t>(w) * static_cast<size_t>(h), crows = static_cast<size_t>((h + 1) / 2);
        out->w = w;
        out->h = h;
        out->data.resize(ysize + static_cast<size_t>(w) * crows);
        uint8_t* y = out->data.data();
        uint8_t* uv = y + ysize;
        const int pf = f->format;
        if (pf == AV_PIX_FMT_YUV420P || pf == AV_PIX_FMT_YUVJ420P) {
            for (int r = 0; r < h; r++) std::memcpy(y + static_cast<size_t>(r) * w, f->data[0] + static_cast<ptrdiff_t>(r) * f->linesize[0], static_cast<size_t>(w));
            const int cw = (w + 1) / 2;
            for (size_t r = 0; r < crows; r++) {
                const uint8_t* u = f->data[1] + static_cast<ptrdiff_t>(r) * f->linesize[1];
                const uint8_t* v = f->data[2] + static_cast<ptrdiff_t>(r) * f->linesize[2];
                uint8_t* o = uv + r * static_cast<size_t>(w);
                for (int x = 0; x < cw; x++) {
                    o[2 * x] = u[x];
                    if (2 * x + 1 < w) o[2 * x + 1] = v[x];
                }
            }
            return true;
        }
        if (pf == AV_PIX_FMT_NV12) {
            for (int r = 0; r < h; r++) std::memcpy(y + static_cast<size_t>(r) * w, f->data[0] + static_cast<ptrdiff_t>(r) * f->linesize[0], static_cast<size_t>(w));
            for (size_t r = 0; r < crows; r++) std::memcpy(uv + r * static_cast<size_t>(w), f->data[1] + static_cast<ptrdiff_t>(r) * f->linesize[1], static_cast<size_t>(w));
            return true;
        }
        // any other format: libswscale (10-bit, 4:2:2, 4:4:4, ... come out as 8-bit 4:2:0)
        t.sws = sws_getCachedContext(t.sws, w, h, static_cast<AVPixelFormat>(pf), w, h, AV_PIX_FMT_NV12, SWS_BILINEAR, nullptr, nullptr, nullptr);
        if (!t.sws) return false;
        uint8_t* dst[4] = {y, uv, nullptr, nullptr};
        int dls[4] = {w, w, 0, 0};
        return sws_scale(t.sws, f->data, f->linesize, 0, h, dst, dls) == h;
    }

    // Audio frame -> s16 interleaved at the track's rate and channels. May append nothing (a resampler still filling).
    bool audio_out(TrackState& t, const TrackInfo& ti, const AVFrame* f, Sample* out) {
        if (!t.swr) {
            AVChannelLayout outl;
            av_channel_layout_default(&outl, ti.ch);
            const int r = swr_alloc_set_opts2(&t.swr, &outl, AV_SAMPLE_FMT_S16, ti.rate, &f->ch_layout, static_cast<AVSampleFormat>(f->format),
                                              f->sample_rate, 0, nullptr);
            av_channel_layout_uninit(&outl);
            if (r < 0 || swr_init(t.swr) < 0) { swr_free(&t.swr); return false; }
        }
        const int cap = swr_get_out_samples(t.swr, f ? f->nb_samples : 0) + 64;
        out->data.resize(static_cast<size_t>(cap) * static_cast<size_t>(ti.ch) * 2);
        uint8_t* o = out->data.data();
        const int n = swr_convert(t.swr, &o, cap, f ? const_cast<const uint8_t**>(f->extended_data) : nullptr, f ? f->nb_samples : 0);
        if (n < 0) return false;
        out->data.resize(static_cast<size_t>(n) * static_cast<size_t>(ti.ch) * 2);
        return true;
    }

    ReadStatus read(int track, Sample* out) {
        TrackState& t = ts[static_cast<size_t>(track)];
        const TrackInfo& ti = tracks[static_cast<size_t>(track)];
        if (!t.selected || !t.dec) return ReadStatus::Error;
        if (t.ended) return ReadStatus::End;
        const AVRational tb = t.st->time_base;
        for (;;) {
            const int r = avcodec_receive_frame(t.dec, t.frame);
            if (r == 0) {
                int64_t pts = t.frame->best_effort_timestamp;
                int64_t us = pts == AV_NOPTS_VALUE ? t.next_us : to_us(pts, tb);
                if (us == INT64_MIN) us = 0;
                int64_t len_us = 0;
                bool ok;
                out->w = out->h = 0;
                if (ti.kind == Kind::Video) {
                    ok = video_out(t, t.frame, out);
                    const double fps = ti.fps > 0 ? ti.fps : 30.0;
                    len_us = static_cast<int64_t>(1e6 / fps);
                } else {
                    len_us = t.frame->sample_rate > 0 ? static_cast<int64_t>(t.frame->nb_samples) * 1000000 / t.frame->sample_rate : 0;
                    ok = audio_out(t, ti, t.frame, out);
                }
                av_frame_unref(t.frame);
                t.next_us = us + len_us;
                if (!ok) return ReadStatus::Error;
                if (ti.kind == Kind::Audio && out->data.empty()) continue;
                if (t.floor_us != INT64_MIN && us + (ti.kind == Kind::Video ? 0 : len_us) < t.floor_us) continue;   // before the seek target
                out->us = us;
                return ReadStatus::Ok;
            }
            if (r == AVERROR_EOF) {
                t.ended = true;
                if (ti.kind == Kind::Audio && t.swr) {   // the converter's tail
                    if (audio_out(t, ti, nullptr, out) && !out->data.empty()) {
                        out->us = t.next_us == INT64_MIN ? 0 : t.next_us;
                        return ReadStatus::Ok;
                    }
                }
                return ReadStatus::End;
            }
            if (r != AVERROR(EAGAIN)) return ReadStatus::Error;
            // the decoder wants input
            if (t.pkts.empty()) demux_for(track);
            if (t.pkts.empty()) {
                if (t.eof_sent) { t.ended = true; return ReadStatus::End; }
                t.eof_sent = true;
                avcodec_send_packet(t.dec, nullptr);
                continue;
            }
            AVPacket* p = t.pkts.front();
            t.pkts.pop_front();
            const int s = avcodec_send_packet(t.dec, p);
            av_packet_free(&p);
            if (s < 0 && s != AVERROR(EAGAIN) && s != AVERROR_INVALIDDATA) return ReadStatus::Error;
        }
    }
};

Source::Source(std::unique_ptr<Impl> i) : impl_(std::move(i)) {}
Source::~Source() = default;

std::unique_ptr<Source> Source::open(std::vector<uint8_t> data, std::string* err) {
    auto im = std::make_unique<Impl>();
    im->data = std::move(data);
    im->io = MemIo{im->data.data(), im->data.size(), 0};
    unsigned char* iobuf = static_cast<unsigned char*>(av_malloc(1 << 16));
    if (!iobuf) { if (err) *err = "out of memory"; return nullptr; }
    im->avio = avio_alloc_context(iobuf, 1 << 16, 0, &im->io, mem_read, nullptr, mem_seek);
    if (!im->avio) { av_free(iobuf); if (err) *err = "out of memory"; return nullptr; }
    im->fmt = avformat_alloc_context();
    if (!im->fmt) { if (err) *err = "out of memory"; return nullptr; }
    im->fmt->pb = im->avio;
    im->fmt->flags |= AVFMT_FLAG_CUSTOM_IO;
    AVDictionary* opts = nullptr;
    av_dict_set(&opts, "ignore_editlist", "1", 0);   // the protocol layer applies the edit list itself, as movie_mf.cpp does
    int r = avformat_open_input(&im->fmt, nullptr, nullptr, &opts);
    av_dict_free(&opts);
    if (r < 0) {
        if (err) *err = "avformat_open_input: " + av_err(r);
        return nullptr;   // avformat_open_input freed fmt
    }
    if ((r = avformat_find_stream_info(im->fmt, nullptr)) < 0) {
        if (err) *err = "avformat_find_stream_info: " + av_err(r);
        return nullptr;
    }
    im->pkt = av_packet_alloc();
    if (im->fmt->duration > 0) im->duration_us = im->fmt->duration;   // AV_TIME_BASE is microseconds
    const unsigned n = im->fmt->nb_streams;
    im->ts.resize(n);
    im->tracks.resize(n);
    for (unsigned i = 0; i < n; i++) {
        AVStream* st = im->fmt->streams[i];
        const AVCodecParameters* cp = st->codecpar;
        TrackState& t = im->ts[i];
        TrackInfo& ti = im->tracks[i];
        t.st = st;
        st->discard = AVDISCARD_NONE;
        if (cp->codec_type == AVMEDIA_TYPE_VIDEO && !(st->disposition & AV_DISPOSITION_ATTACHED_PIC)) {
            ti.kind = Kind::Video;
            ti.mime = video_mime(cp->codec_id);
            ti.w = cp->width;
            ti.h = cp->height;
            const AVRational fr = st->avg_frame_rate.num ? st->avg_frame_rate : st->r_frame_rate;
            ti.fps = fr.den ? static_cast<double>(fr.num) / static_cast<double>(fr.den) : 0.0;
            ti.bitrate = static_cast<int>(std::max<int64_t>(cp->bit_rate, 0));
            // the game's conversion: BT.601 only when the stream says so (unknown is BT.709 limited, what the MF path derives from an unset matrix)
            const bool bt601 = cp->color_space == AVCOL_SPC_SMPTE170M || cp->color_space == AVCOL_SPC_BT470BG;
            const bool full = cp->color_range == AVCOL_RANGE_JPEG;
            ti.colorspace = bt601 ? (full ? 1 : 0) : (full ? 3 : 2);
        } else if (cp->codec_type == AVMEDIA_TYPE_AUDIO) {
            ti.kind = Kind::Audio;
            ti.mime = audio_mime(cp->codec_id);
            ti.rate = cp->sample_rate;
            ti.ch = cp->ch_layout.nb_channels;
            ti.bitrate = static_cast<int>(std::max<int64_t>(cp->bit_rate, 0));
        } else {
            ti.kind = Kind::Other;
            ti.mime = "application/octet-stream";
            st->discard = AVDISCARD_ALL;
        }
    }
    // end of each track's media, and the MP4 edit lists: the i-th video (audio) trak of the file is the i-th video (audio) stream
    for (unsigned i = 0; i < n; i++) {
        const AVStream* st = im->fmt->streams[i];
        if (st->duration > 0) im->tracks[i].end_us = to_us(st->duration, st->time_base) + (st->start_time != AV_NOPTS_VALUE ? to_us(st->start_time, st->time_base) : 0);
    }
    Mp4Walker mw{im->data.data(), im->data.size()};
    if (std::strcmp(im->fmt->iformat->name, "mov,mp4,m4a,3gp,3g2,mj2") == 0) mw.walk(0, im->data.size(), -1);
    size_t used_v = 0, used_a = 0;
    for (const Mp4Track& mt : mw.tracks) {
        const AVMediaType want = mt.handler == fcc('v', 'i', 'd', 'e') ? AVMEDIA_TYPE_VIDEO : mt.handler == fcc('s', 'o', 'u', 'n') ? AVMEDIA_TYPE_AUDIO : AVMEDIA_TYPE_UNKNOWN;
        if (want == AVMEDIA_TYPE_UNKNOWN) continue;
        size_t& used = want == AVMEDIA_TYPE_VIDEO ? used_v : used_a;
        size_t seen = 0;
        for (unsigned i = 0; i < n; i++) {
            if (im->fmt->streams[i]->codecpar->codec_type != want) continue;
            if (seen++ != used) continue;
            if (mt.has_edit) im->tracks[i].offset_us = mt.offset_us();
            break;
        }
        used++;
    }
    return std::unique_ptr<Source>(new Source(std::move(im)));
}

int64_t Source::duration_us() const { return impl_->duration_us; }
const std::vector<TrackInfo>& Source::tracks() const { return impl_->tracks; }

SelectResult Source::select(int track, std::string* why) {
    Impl& im = *impl_;
    if (track < 0 || static_cast<size_t>(track) >= im.ts.size()) return SelectResult::Failed;
    TrackState& t = im.ts[static_cast<size_t>(track)];
    TrackInfo& ti = im.tracks[static_cast<size_t>(track)];
    if (t.selected) return SelectResult::Ok;
    if (ti.kind == Kind::Other) { t.selected = true; return SelectResult::Ok; }   // nothing to decode; its packets are dropped
    const AVCodecParameters* cp = t.st->codecpar;
    const AVCodec* codec = nullptr;
    if (cp->codec_id == AV_CODEC_ID_H264) {
        codec = find_h264(g_h264_skip.load());
        if (!codec) {
            if (why) *why = "no H.264 decoder in this FFmpeg (neither the native h264 nor libopenh264): install the full FFmpeg libraries "
                            "(Fedora: libavcodec-freeworld from RPM Fusion)";
            return SelectResult::NoDecoder;
        }
    } else {
        codec = avcodec_find_decoder(cp->codec_id);
        if (!codec) {
            if (why) *why = std::string("no FFmpeg decoder for ") + avcodec_get_name(cp->codec_id);
            return SelectResult::NoDecoder;
        }
    }
    t.dec = avcodec_alloc_context3(codec);
    if (!t.dec) { if (why) *why = "out of memory"; return SelectResult::Failed; }
    int r = avcodec_parameters_to_context(t.dec, cp);
    if (r >= 0) {
        t.dec->pkt_timebase = t.st->time_base;
        if (ti.kind == Kind::Video) {
            t.dec->thread_count = 4;
            t.dec->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;
        }
        r = avcodec_open2(t.dec, codec, nullptr);
    }
    if (r < 0) {
        if (why) *why = std::string("opening ") + codec->name + ": " + av_err(r);
        Impl::release(t);
        return SelectResult::Failed;
    }
    t.frame = av_frame_alloc();
    t.dec_name = codec->name;
    t.selected = true;
    t.eof_sent = t.ended = false;
    // what the decoder says now is what comes out (MF's SetCurrentMediaType read back the same way)
    if (ti.kind == Kind::Video) {
        if (t.dec->width > 0) { ti.w = t.dec->width; ti.h = t.dec->height; }
    } else {
        if (t.dec->sample_rate > 0) ti.rate = t.dec->sample_rate;
        if (t.dec->ch_layout.nb_channels > 0) ti.ch = t.dec->ch_layout.nb_channels;
    }
    return SelectResult::Ok;
}

void Source::deselect(int track) {
    if (track < 0 || static_cast<size_t>(track) >= impl_->ts.size()) return;
    Impl::release(impl_->ts[static_cast<size_t>(track)]);
}

ReadStatus Source::read(int track, Sample* out) {
    if (track < 0 || static_cast<size_t>(track) >= impl_->ts.size()) return ReadStatus::Error;
    if (impl_->tracks[static_cast<size_t>(track)].kind == Kind::Other) return ReadStatus::End;
    return impl_->read(track, out);
}

bool Source::seek(int64_t us) {
    Impl& im = *impl_;
    if (us < 0) us = 0;
    if (av_seek_frame(im.fmt, -1, us, AVSEEK_FLAG_BACKWARD) < 0) {
        // a file that cannot seek back to its start (some streamed layouts): reopen the position by the first stream's start
        if (av_seek_frame(im.fmt, -1, INT64_MIN, 0) < 0 && us != 0) return false;
    }
    im.demux_eof = false;
    for (TrackState& t : im.ts) {
        for (AVPacket* p : t.pkts) av_packet_free(&p);
        t.pkts.clear();
        if (t.dec) avcodec_flush_buffers(t.dec);
        if (t.swr) { swr_free(&t.swr); }
        t.eof_sent = t.ended = false;
        t.floor_us = us > 0 ? us : INT64_MIN;
        t.next_us = INT64_MIN;
    }
    return true;
}

std::string Source::decoder_name(int track) const {
    if (track < 0 || static_cast<size_t>(track) >= impl_->ts.size()) return {};
    return impl_->ts[static_cast<size_t>(track)].dec_name;
}

std::string h264_decoder_name(unsigned skip) {
    const AVCodec* c = find_h264(skip);
    return c ? c->name : std::string();
}
void set_h264_decoder_skip(unsigned skip) { g_h264_skip.store(skip); }

}  // namespace nxrt::media::ff
