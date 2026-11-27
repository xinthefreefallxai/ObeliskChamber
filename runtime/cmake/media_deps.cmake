# SPDX-License-Identifier: GPL-3.0-or-later
# FFmpeg (LGPL libraries, system install) for the Linux movie player (src/media/movie_ffmpeg*.cpp; Windows uses Media Foundation). Found through
# pkg-config (libavformat libavcodec libavutil libswresample libswscale); NXRT_FFMPEG is ON on Linux and a missing library is an error. The
# build needs only the headers of Fedora's `-free` FFmpeg; at run time the H.264 decoder comes from the full libavcodec (RPM Fusion's
# libavcodec-freeworld, same ABI) or from libopenh264, else H.264 movies are skipped with a log line (movie_ffmpeg_decode.cpp).
if(NXRT_LINUX)
    set(_nxrt_ffmpeg_default ON)
else()
    set(_nxrt_ffmpeg_default OFF)
endif()
option(NXRT_FFMPEG "Build the FFmpeg movie backend (src/media/movie_ffmpeg*.cpp)" ${_nxrt_ffmpeg_default})
if(NXRT_LINUX AND NOT NXRT_FFMPEG)
    message(FATAL_ERROR "NXRT_FFMPEG=OFF: the Linux movie player is built on FFmpeg (src/media/movie_ffmpeg.cpp)")
endif()
if(NXRT_FFMPEG)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(NXRT_FFMPEG_LIBS REQUIRED IMPORTED_TARGET libavformat libavcodec libavutil libswresample libswscale)
    target_link_libraries(nxrt PUBLIC PkgConfig::NXRT_FFMPEG_LIBS)
    message(STATUS "nxrt: FFmpeg libavformat ${NXRT_FFMPEG_LIBS_libavformat_VERSION}, libavcodec ${NXRT_FFMPEG_LIBS_libavcodec_VERSION} (movies)")
endif()

# libvpx (BSD-3-Clause; x86inc macros ISC) for the host nn::codec VP9/VP8 decoders (src/media/video_codec.cpp).
# libvpx builds with its own configure script, not CMake, so it is taken prebuilt from vcpkg, static with the static MSVC runtime (/MT)
# like everything else here:
#     vcpkg install libvpx:x64-windows-static        (vcpkg port libvpx 1.16.0#3)
# NXRT_LIBVPX_ROOT points at that install (default: C:/vcpkg, then $VCPKG_ROOT) (the folder with include/vpx and lib/vpx.lib). Without it the runtime builds without the
# decoders (NXRT_HAVE_LIBVPX=0) and Switch 2 movies are left out.
set(NXRT_LIBVPX_ROOT "" CACHE PATH "vcpkg x64-windows-static install with libvpx (include/vpx, lib/vpx.lib); empty: look in the usual places")
set(_nxrt_vpx_roots "${NXRT_LIBVPX_ROOT}" "C:/vcpkg/installed/x64-windows-static")
if(DEFINED ENV{VCPKG_ROOT})
    list(APPEND _nxrt_vpx_roots "$ENV{VCPKG_ROOT}/installed/x64-windows-static")
endif()
list(TRANSFORM _nxrt_vpx_roots APPEND "/include" OUTPUT_VARIABLE _nxrt_vpx_inc)
list(TRANSFORM _nxrt_vpx_roots APPEND "/lib" OUTPUT_VARIABLE _nxrt_vpx_lib)
find_path(NXRT_LIBVPX_INCLUDE vpx/vpx_decoder.h PATHS ${_nxrt_vpx_inc} NO_DEFAULT_PATH)
find_library(NXRT_LIBVPX_LIB NAMES vpx vpxmt PATHS ${_nxrt_vpx_lib} NO_DEFAULT_PATH)
if(NXRT_LIBVPX_INCLUDE AND NXRT_LIBVPX_LIB)
    message(STATUS "nxrt: libvpx ${NXRT_LIBVPX_LIB} (host VP9/VP8 decoders)")
    target_include_directories(nxrt SYSTEM PRIVATE "${NXRT_LIBVPX_INCLUDE}")
    target_link_libraries(nxrt PUBLIC "${NXRT_LIBVPX_LIB}")
    target_compile_definitions(nxrt PRIVATE NXRT_HAVE_LIBVPX=1)
else()
    message(STATUS "nxrt: libvpx not found (looked in: ${_nxrt_vpx_roots}): no host video decoders")
    target_compile_definitions(nxrt PRIVATE NXRT_HAVE_LIBVPX=0)
endif()

# dav1d (BSD-2-Clause, third_party/dav1d) for the Switch 2 movie player's AV1 decoder (src/media/movie_vdec.cpp): built from source, with
# its x86-64 assembly when NASM is found (NXRT_DAV1D_ASM, third_party/dav1d/CMakeLists.txt). A release build should pass
# -DNXRT_DAV1D_ASM=ON so a missing NASM fails the configure instead of shipping the C-only decoder (too slow for 1440p movies).
# Linux: the same sources, config.h picks the POSIX settings, dav1d's own pthread code replaces the Windows thread shim, NASM writes elf64.
set(_nxrt_dav1d_default ON)
option(NXRT_DAV1D "Build dav1d for AV1 movies (src/media/movie_vdec.cpp)" ${_nxrt_dav1d_default})
if(NXRT_DAV1D)
    add_subdirectory("${CMAKE_CURRENT_LIST_DIR}/../third_party/dav1d" "${CMAKE_BINARY_DIR}/third_party/dav1d")
    target_link_libraries(nxrt PUBLIC nxrt_dav1d)
    target_compile_definitions(nxrt PRIVATE NXRT_HAVE_DAV1D=1)
    if(NXRT_DAV1D_ASM)
        target_compile_definitions(nxrt PRIVATE NXRT_DAV1D_ASM_BUILT=1)
        message(STATUS "nxrt: dav1d with its x86-64 assembly (NASM: ${NXRT_NASM})")
    else()
        target_compile_definitions(nxrt PRIVATE NXRT_DAV1D_ASM_BUILT=0)
        message(WARNING "nxrt: dav1d is C only (no NASM found): 1440p movies decode too slowly and fall behind their sound. "
                        "Install NASM 2.14+ or pass -DNXRT_NASM=<path to nasm.exe>; a release build passes -DNXRT_DAV1D_ASM=ON.")
    endif()
else()
    target_compile_definitions(nxrt PRIVATE NXRT_HAVE_DAV1D=0)
endif()
