# SPDX-License-Identifier: GPL-3.0-or-later
# FFmpeg (LGPL libraries, system install) for the Linux movie player (src/media/movie_ffmpeg*.cpp; Windows uses Media Foundation). The
# runtime does NOT link FFmpeg: the build needs only its headers (found through pkg-config: libavformat libavcodec libavutil libswresample
# libswscale; Fedora's `-free` devel packages are enough), and src/media/ffmpeg_dl.cpp dlopens the five libraries by soname at run time, so a
# missing FFmpeg only takes the FFmpeg movie path out (one log line). NXRT_FFMPEG (declared in CMakeLists.txt, ON on Linux) says whether the
# backend is built at all; OFF builds src/media/movie_none.cpp instead, which plays nothing. At run time the H.264 decoder comes from the full
# libavcodec (RPM Fusion's libavcodec-freeworld, same ABI) or from libopenh264, else H.264 movies are skipped with a log line
# (movie_ffmpeg_decode.cpp). Game (Switch 2) movies do not use FFmpeg: they are VP9/VP8/AV1 on the host decoders below.
if(NXRT_FFMPEG)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(NXRT_FFMPEG_LIBS REQUIRED IMPORTED_TARGET libavformat libavcodec libavutil libswresample libswscale)
    # Headers only: IMPORTED_TARGET would add the link libraries, so take the include directories out of it.
    target_include_directories(nxrt SYSTEM PRIVATE ${NXRT_FFMPEG_LIBS_INCLUDE_DIRS})
    target_link_libraries(nxrt PUBLIC ${CMAKE_DL_LIBS})
    message(STATUS "nxrt: FFmpeg headers ${NXRT_FFMPEG_LIBS_libavformat_VERSION}/${NXRT_FFMPEG_LIBS_libavcodec_VERSION}: loaded with dlopen at run time "
                   "(sonames of the header majors, not linked)")
endif()

# libvpx (BSD-3-Clause; x86inc macros ISC) for the host nn::codec VP9/VP8 decoders (src/media/video_codec.cpp).
# Windows: libvpx builds with its own configure script, not CMake, so it is taken prebuilt from vcpkg, static with the static MSVC runtime
# (/MT) like everything else here:
#     vcpkg install libvpx:x64-windows-static        (vcpkg port libvpx 1.16.0#3)
# NXRT_LIBVPX_ROOT points at that install (default: C:/vcpkg, then $VCPKG_ROOT) (the folder with include/vpx and lib/vpx.lib). Without it the runtime builds without the
# decoders (NXRT_HAVE_LIBVPX=0) and Switch 2 movies are left out.
# Linux: the same v1.16.0, built static from the sources runtime/scripts/fetch_libvpx.sh fetches (cmake/libvpx_linux.cmake); no system libvpx.
set(NXRT_LIBVPX_JOBS 8 CACHE STRING "make jobs for the libvpx build (Linux)")
set(NXRT_LIBVPX_ROOT "" CACHE PATH "vcpkg x64-windows-static install with libvpx (include/vpx, lib/vpx.lib); empty: look in the usual places")
if(NXRT_LINUX)
    include(${CMAKE_CURRENT_LIST_DIR}/libvpx_linux.cmake)
    if(NXRT_LIBVPX_FOUND)
        message(STATUS "nxrt: libvpx v1.16.0 ON (static, built from ${NXRT_LIBVPX_SRC}; host VP9/VP8 decoders)")
        target_link_libraries(nxrt PUBLIC nxrt_libvpx)
        target_compile_definitions(nxrt PRIVATE NXRT_HAVE_LIBVPX=1)
    else()
        message(STATUS "nxrt: libvpx sources not found: no host video decoders (movies are left out); run runtime/scripts/fetch_libvpx.sh and configure again")
        target_compile_definitions(nxrt PRIVATE NXRT_HAVE_LIBVPX=0)
    endif()
else()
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
