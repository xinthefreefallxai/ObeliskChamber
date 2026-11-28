# SPDX-License-Identifier: GPL-3.0-or-later
# libvpx v1.16.0 for the host VP9/VP8 decoders on Linux, built static from the pinned sources that runtime/scripts/fetch_libvpx.sh puts in
# third_party/libvpx (git-ignored). libvpx has its own configure script rather than CMake, so ExternalProject runs it at build time with the
# compiler of this build (CMAKE_C_COMPILER, so a Zig or clang toolchain is honoured; no system libvpx is used) and the result is imported as
# the target nxrt_libvpx. Only the decoders are built, PIC, no examples/tools/docs/tests, NASM for the x86 assembly. Without the sources the
# runtime builds without the decoders and says how to get them. Included from media_deps.cmake; sets NXRT_LIBVPX_FOUND.
set(NXRT_LIBVPX_SRC "${CMAKE_CURRENT_LIST_DIR}/../third_party/libvpx")
cmake_path(NORMAL_PATH NXRT_LIBVPX_SRC)
set(NXRT_LIBVPX_FOUND OFF)
if(EXISTS "${NXRT_LIBVPX_SRC}/configure" AND EXISTS "${NXRT_LIBVPX_SRC}/vpx/vpx_decoder.h")
    include(ExternalProject)
    set(_vpx_prefix "${CMAKE_BINARY_DIR}/third_party/libvpx")
    set(_vpx_lib "${_vpx_prefix}/build/libvpx.a")
    # The toolchain: configure takes CC/CXX/AR from the environment; a compiler given as "launcher compiler" (CMAKE_C_COMPILER_ARG1) is kept.
    set(_vpx_cc "${CMAKE_C_COMPILER}")
    set(_vpx_cxx "${CMAKE_CXX_COMPILER}")
    if(CMAKE_C_COMPILER_ARG1)
        string(STRIP "${CMAKE_C_COMPILER_ARG1}" _a1)
        set(_vpx_cc "${_vpx_cc} ${_a1}")
    endif()
    if(CMAKE_CXX_COMPILER_ARG1)
        string(STRIP "${CMAKE_CXX_COMPILER_ARG1}" _a2)
        set(_vpx_cxx "${_vpx_cxx} ${_a2}")
    endif()
    set(_vpx_env ${CMAKE_COMMAND} -E env "CC=${_vpx_cc}" "CXX=${_vpx_cxx}" "AR=${CMAKE_AR}" "LD=${_vpx_cc}")
    if(CMAKE_RANLIB)
        list(APPEND _vpx_env "RANLIB=${CMAKE_RANLIB}")
    endif()
    # -fPIC (--enable-pic) keeps the archive linkable into a PIE; the generic x86_64-linux-gcc target with CC overridden works for clang too.
    ExternalProject_Add(nxrt_libvpx_build
        SOURCE_DIR "${NXRT_LIBVPX_SRC}"
        BINARY_DIR "${_vpx_prefix}/build"
        STAMP_DIR "${_vpx_prefix}/stamp"
        TMP_DIR "${_vpx_prefix}/tmp"
        DOWNLOAD_COMMAND ""
        UPDATE_COMMAND ""
        PATCH_COMMAND ""
        CONFIGURE_COMMAND ${_vpx_env} "${NXRT_LIBVPX_SRC}/configure" --target=x86_64-linux-gcc --enable-pic --enable-static --disable-shared
            --disable-examples --disable-tools --disable-docs --disable-unit-tests --disable-install-docs --disable-install-bins
            --enable-vp8-decoder --enable-vp9-decoder --disable-vp8-encoder --disable-vp9-encoder --disable-webm-io --disable-libyuv
            --enable-optimizations --as=nasm
        BUILD_COMMAND ${_vpx_env} make -j${NXRT_LIBVPX_JOBS} libvpx.a
        INSTALL_COMMAND ""
        BUILD_BYPRODUCTS "${_vpx_lib}"
        USES_TERMINAL_BUILD OFF
        LOG_CONFIGURE ON LOG_BUILD ON)
    add_library(nxrt_libvpx STATIC IMPORTED GLOBAL)
    set_target_properties(nxrt_libvpx PROPERTIES IMPORTED_LOCATION "${_vpx_lib}" INTERFACE_INCLUDE_DIRECTORIES "${NXRT_LIBVPX_SRC}")
    add_dependencies(nxrt_libvpx nxrt_libvpx_build)
    set(NXRT_LIBVPX_FOUND ON)
endif()
