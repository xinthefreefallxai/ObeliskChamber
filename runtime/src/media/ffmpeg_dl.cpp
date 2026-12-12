// SPDX-License-Identifier: GPL-3.0-or-later
// FFmpeg loader: see ffmpeg_dl.h. dlopen by bare soname (nxrt::os::dynlib), one symbol lookup per table member; all five libraries must load
// and every symbol must resolve, else the whole set is released and the loader reports why.
#include "ffmpeg_dl.h"

#include <mutex>
#include <type_traits>
#include <utility>

#include "nxrt/os/dynlib.h"

namespace nxrt::media::ffdl {

Names Names::defaults() {
    auto so = [](const char* lib, int major) { return std::string(lib) + ".so." + std::to_string(major); };
    return {so("libavutil", LIBAVUTIL_VERSION_MAJOR), so("libavcodec", LIBAVCODEC_VERSION_MAJOR), so("libavformat", LIBAVFORMAT_VERSION_MAJOR),
            so("libswresample", LIBSWRESAMPLE_VERSION_MAJOR), so("libswscale", LIBSWSCALE_VERSION_MAJOR)};
}

Loader::~Loader() {
    for (void* l : libs_)
        if (l) os::dynlib_close(static_cast<os::DynLib*>(l));
}

bool Loader::load(const Names& n, std::string* why) {
    if (tried_) {
        if (why) *why = why_;
        return ok_;
    }
    tried_ = true;
    auto fail = [&](std::string w) {
        for (void*& l : libs_) {
            if (l) os::dynlib_close(static_cast<os::DynLib*>(l));
            l = nullptr;
        }
        api_ = Api{};
        why_ = std::move(w);
        if (why) *why = why_;
        return false;
    };
    const std::string* names[5] = {&n.avutil, &n.avcodec, &n.avformat, &n.swresample, &n.swscale};
    for (int i = 0; i < 5; i++) {
        os::DynLib* l = os::dynlib_open(*names[i]);
        if (!l) return fail("cannot load " + *names[i] + ": " + os::dynlib_error());
        libs_[i] = l;
    }
    auto sym = [&](int lib, const char* name) { return os::dynlib_symbol(static_cast<os::DynLib*>(libs_[lib]), name); };
    std::string missing;
    // Each X(name) assigns api_.name from library index `lib`.
#define NXRT_FFDL_LOAD(lib) [&](auto& slot, const char* name) { \
        slot = reinterpret_cast<std::remove_reference_t<decltype(slot)>>(sym(lib, name)); \
        if (!slot) missing += (missing.empty() ? "" : ", ") + std::string(name); }
    {
        auto put = NXRT_FFDL_LOAD(0);
#define X(n) put(api_.n, #n);
        NXRT_FFDL_AVUTIL(X)
#undef X
    }
    {
        auto put = NXRT_FFDL_LOAD(1);
#define X(n) put(api_.n, #n);
        NXRT_FFDL_AVCODEC(X)
#undef X
    }
    {
        auto put = NXRT_FFDL_LOAD(2);
#define X(n) put(api_.n, #n);
        NXRT_FFDL_AVFORMAT(X)
#undef X
    }
    {
        auto put = NXRT_FFDL_LOAD(3);
#define X(n) put(api_.n, #n);
        NXRT_FFDL_SWRESAMPLE(X)
#undef X
    }
    {
        auto put = NXRT_FFDL_LOAD(4);
#define X(n) put(api_.n, #n);
        NXRT_FFDL_SWSCALE(X)
#undef X
    }
#undef NXRT_FFDL_LOAD
    if (!missing.empty()) return fail("the FFmpeg libraries lack: " + missing);
    ok_ = true;
    if (why) why->clear();
    return true;
}

Loader& global() {
    static Loader l;
    static std::once_flag once;
    std::call_once(once, [] {
        l.load(Names::defaults());
    });
    return l;
}

}  // namespace nxrt::media::ffdl
