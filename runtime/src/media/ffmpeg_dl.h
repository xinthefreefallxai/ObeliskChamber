// SPDX-License-Identifier: GPL-3.0-or-later
// FFmpeg loaded at run time (Linux movie player, movie_ffmpeg*.cpp). The runtime no longer links FFmpeg: it needs the FFmpeg *headers* to
// build, and at run time dlopens libavutil / libavcodec / libavformat / libswresample / libswscale by soname, so a binary built on one
// distribution starts everywhere and only the movie path depends on the user having FFmpeg installed.
//
// The sonames are "<lib>.so.<major>" with the majors of the headers this was built against (LIBAVCODEC_VERSION_MAJOR etc.): FFmpeg changes
// struct layouts between majors, and this code reads struct fields (AVFrame, AVCodecParameters, ...) directly, so a library of another major
// is not ABI-compatible and is not tried. A missing library or symbol leaves the API unavailable: available() is false, the reason is
// in unavailable_reason(), and the movie code reports "unavailable" instead of crashing.
//
// Use: include this file *after* the FFmpeg headers in a .cpp, define NXRT_FFDL_REDIRECT before including it, and the plain FFmpeg function
// names in that file call through the loaded table (the macros at the end of the header); call available() first, since an unloaded table
// holds null pointers.
#pragma once
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
#include <libavutil/dict.h>
#include <libavutil/error.h>
#include <libavutil/imgutils.h>
#include <libavutil/log.h>
#include <libavutil/mathematics.h>
#include <libavutil/mem.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}
#include <string>

// Every FFmpeg function the movie player calls, per library: X(name). Add one here to use it.
#define NXRT_FFDL_AVUTIL(X) \
    X(av_strerror) X(av_rescale_q) X(av_malloc) X(av_free) X(av_freep) X(av_dict_set) X(av_dict_free) X(av_frame_alloc) X(av_frame_free) \
    X(av_frame_unref) X(av_channel_layout_default) \
    X(av_channel_layout_uninit) X(av_log_format_line) X(av_log_set_callback)
#define NXRT_FFDL_AVCODEC(X) \
    X(av_packet_alloc) X(av_packet_clone) X(av_packet_free) X(av_packet_unref) X(avcodec_alloc_context3) X(avcodec_find_decoder) X(avcodec_find_decoder_by_name) X(avcodec_flush_buffers) X(avcodec_free_context) \
    X(avcodec_get_name) X(avcodec_open2) X(avcodec_parameters_to_context) X(avcodec_receive_frame) X(avcodec_send_packet)
#define NXRT_FFDL_AVFORMAT(X) \
    X(avformat_alloc_context) X(avformat_close_input) X(avformat_find_stream_info) X(avformat_open_input) X(avio_alloc_context) \
    X(avio_context_free) X(av_read_frame) X(av_seek_frame)
#define NXRT_FFDL_SWRESAMPLE(X) X(swr_alloc_set_opts2) X(swr_convert) X(swr_free) X(swr_get_out_samples) X(swr_init)
#define NXRT_FFDL_SWSCALE(X) X(sws_freeContext) X(sws_getCachedContext) X(sws_scale)

namespace nxrt::media::ffdl {

// The function table. The members have the FFmpeg functions' own types (decltype of the header declaration).
struct Api {
#define NXRT_FFDL_MEMBER(n) decltype(&::n) n = nullptr;
    NXRT_FFDL_AVUTIL(NXRT_FFDL_MEMBER) NXRT_FFDL_AVCODEC(NXRT_FFDL_MEMBER) NXRT_FFDL_AVFORMAT(NXRT_FFDL_MEMBER)
    NXRT_FFDL_SWRESAMPLE(NXRT_FFDL_MEMBER) NXRT_FFDL_SWSCALE(NXRT_FFDL_MEMBER)
#undef NXRT_FFDL_MEMBER
};

// The five library names a load tries (bare sonames, searched by the system loader).
struct Names {
    std::string avutil, avcodec, avformat, swresample, swscale;
    static Names defaults();   // "libavutil.so.<major of the headers>" and so on
};

// One loaded set of libraries. The process-wide one (global()) is what the movie player uses; tests build their own with other names.
class Loader {
public:
    ~Loader();
    // Loads the libraries and resolves every function. False with `why` set (and the table left unusable) when one is missing. Loading twice
    // is a no-op that repeats the first result. The libraries stay loaded until the destructor (FFmpeg is not safe to unload while in use).
    bool load(const Names& names, std::string* why = nullptr);
    bool available() const { return ok_; }
    const std::string& unavailable_reason() const { return why_; }
    const Api& api() const { return api_; }

private:
    bool tried_ = false, ok_ = false;
    std::string why_;
    Api api_;
    void* libs_[5] = {};
};

// The process-wide loader: the first call loads Names::defaults(). It does not log (the movie player does, once, from unavailable_reason()).
Loader& global();
inline bool available() { return global().available(); }
inline const Api& api() { return global().api(); }

}  // namespace nxrt::media::ffdl

#ifdef NXRT_FFDL_REDIRECT
// Calls of the plain function names go through the table; the headers above are already included, so their declarations are unaffected.
#define av_strerror (::nxrt::media::ffdl::api().av_strerror)
#define av_rescale_q (::nxrt::media::ffdl::api().av_rescale_q)
#define av_malloc (::nxrt::media::ffdl::api().av_malloc)
#define av_free (::nxrt::media::ffdl::api().av_free)
#define av_freep (::nxrt::media::ffdl::api().av_freep)
#define av_dict_set (::nxrt::media::ffdl::api().av_dict_set)
#define av_dict_free (::nxrt::media::ffdl::api().av_dict_free)
#define av_frame_alloc (::nxrt::media::ffdl::api().av_frame_alloc)
#define av_frame_free (::nxrt::media::ffdl::api().av_frame_free)
#define av_frame_unref (::nxrt::media::ffdl::api().av_frame_unref)
#define av_packet_alloc (::nxrt::media::ffdl::api().av_packet_alloc)
#define av_packet_clone (::nxrt::media::ffdl::api().av_packet_clone)
#define av_packet_free (::nxrt::media::ffdl::api().av_packet_free)
#define av_packet_unref (::nxrt::media::ffdl::api().av_packet_unref)
#define av_channel_layout_default (::nxrt::media::ffdl::api().av_channel_layout_default)
#define av_channel_layout_uninit (::nxrt::media::ffdl::api().av_channel_layout_uninit)
#define av_log_format_line (::nxrt::media::ffdl::api().av_log_format_line)
#define av_log_set_callback (::nxrt::media::ffdl::api().av_log_set_callback)
#define avcodec_alloc_context3 (::nxrt::media::ffdl::api().avcodec_alloc_context3)
#define avcodec_find_decoder (::nxrt::media::ffdl::api().avcodec_find_decoder)
#define avcodec_find_decoder_by_name (::nxrt::media::ffdl::api().avcodec_find_decoder_by_name)
#define avcodec_flush_buffers (::nxrt::media::ffdl::api().avcodec_flush_buffers)
#define avcodec_free_context (::nxrt::media::ffdl::api().avcodec_free_context)
#define avcodec_get_name (::nxrt::media::ffdl::api().avcodec_get_name)
#define avcodec_open2 (::nxrt::media::ffdl::api().avcodec_open2)
#define avcodec_parameters_to_context (::nxrt::media::ffdl::api().avcodec_parameters_to_context)
#define avcodec_receive_frame (::nxrt::media::ffdl::api().avcodec_receive_frame)
#define avcodec_send_packet (::nxrt::media::ffdl::api().avcodec_send_packet)
#define avformat_alloc_context (::nxrt::media::ffdl::api().avformat_alloc_context)
#define avformat_close_input (::nxrt::media::ffdl::api().avformat_close_input)
#define avformat_find_stream_info (::nxrt::media::ffdl::api().avformat_find_stream_info)
#define avformat_open_input (::nxrt::media::ffdl::api().avformat_open_input)
#define avio_alloc_context (::nxrt::media::ffdl::api().avio_alloc_context)
#define avio_context_free (::nxrt::media::ffdl::api().avio_context_free)
#define av_read_frame (::nxrt::media::ffdl::api().av_read_frame)
#define av_seek_frame (::nxrt::media::ffdl::api().av_seek_frame)
#define swr_alloc_set_opts2 (::nxrt::media::ffdl::api().swr_alloc_set_opts2)
#define swr_convert (::nxrt::media::ffdl::api().swr_convert)
#define swr_free (::nxrt::media::ffdl::api().swr_free)
#define swr_get_out_samples (::nxrt::media::ffdl::api().swr_get_out_samples)
#define swr_init (::nxrt::media::ffdl::api().swr_init)
#define sws_freeContext (::nxrt::media::ffdl::api().sws_freeContext)
#define sws_getCachedContext (::nxrt::media::ffdl::api().sws_getCachedContext)
#define sws_scale (::nxrt::media::ffdl::api().sws_scale)
#endif
