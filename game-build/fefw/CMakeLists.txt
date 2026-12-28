# SPDX-License-Identifier: GPL-3.0-or-later
# ObeliskChamber.exe: the runtime (../../runtime) + the six lifted game libraries (built by ../../recomp/scripts/build_game.cmd fefw into ../../work/build/fefw).
#   pwsh game-build\scripts\build_fefw.ps1          configure + build into game-build\fefw\build\release
# Nothing derived from the game lives here: the libraries are imported from the work folder; the NSOs and the RomFS are read at run time
# where the dump is (the defaults below are baked into fefw_paths.h; [fs] exefs / main / romfs in ObeliskChamber.ini override them).
cmake_minimum_required(VERSION 3.25)
# Static MSVC runtime (/MT), as the runtime and the lifted libraries are built.
if(NOT DEFINED CMAKE_MSVC_RUNTIME_LIBRARY)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()
project(fefw_game C CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

get_filename_component(FEFW_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
set(FEFW_LIB_DIR "${FEFW_ROOT}/work/build/fefw" CACHE PATH "folder with fefw_{main,sdk,subsdk0,subsdk1,subsdk2,rtld}.lib (recomp scripts build_game.cmd fefw)")
# Defaults only: ObeliskChamber.ini ([fs] exefs / main / romfs, written by the launcher) says where the dump is. game/dump/exefs is the copy
# tools/nso/prepare_exefs.py makes from the dump (main uncompressed), so [fs] main can stay empty.
set(FEFW_EXEFS_DEFAULT "game/dump/exefs" CACHE PATH "default [fs] exefs")
set(FEFW_ROMFS_DEFAULT "game/dump/romfs" CACHE PATH "default [fs] romfs")
set(FEFW_MAIN_DEFAULT "" CACHE FILEPATH "default [fs] main: main as an uncompressed NSO (empty: <exefs>/main)")
configure_file(src/fefw_paths.h.in "${CMAKE_CURRENT_BINARY_DIR}/fefw_paths.h" @ONLY)
# fefw_build_id.h: the release version and `git describe`, written at every build (cmake/build_id.cmake) for the log and the reports
add_custom_target(fefw_build_id
    COMMAND "${CMAKE_COMMAND}" "-DROOT=${FEFW_ROOT}" "-DOUT=${CMAKE_CURRENT_BINARY_DIR}/fefw_build_id.h" -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/build_id.cmake"
    BYPRODUCTS "${CMAKE_CURRENT_BINARY_DIR}/fefw_build_id.h"
    COMMENT "Build id (version and git describe)")

add_compile_options("-clang:-fmacro-prefix-map=${FEFW_ROOT}=.")
set(FEFW_RUNTIME_DIR "${FEFW_ROOT}/runtime" CACHE PATH "runtime source tree compiled into ObeliskChamber.exe")
set(NXRT_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(NXRT_GAMES "ObeliskChamber" CACHE STRING "" FORCE)  # runtime/games/ObeliskChamber only
set(NXRT_RECOMP_INCLUDE "${FEFW_ROOT}/recomp/include" CACHE PATH "")
# The ASTC transcoder: the ISPC build of tools/textures when it exists, else built from its sources (cmake/gfx.cmake). It is required:
# without it the first-use stand-ins of ASTC textures cannot be made and most textures draw black, which a test build in a fresh worktree
# (no tools/textures/third_party, which is not in git) used to get silently. Idea from EmblemWeave PR #146 (moistman7, GPL-3.0).
# An OFF that an earlier configure cached by itself (for want of the ISPC build, or of the sources) is dropped once; only an OFF given on
# the command line (-DNXRT_ASTC2BC7=OFF) still builds without it, with a warning, for diagnosis, and for that configure only (see the
# end of this file). A transcoder or tools tree outside this checkout (NXRT_A2B_DIR, NXRT_TOOLS_DIR) is left to cmake/gfx.cmake.
if(DEFINED CACHE{NXRT_ASTC2BC7})
    get_property(_fefw_a2b_doc CACHE NXRT_ASTC2BC7 PROPERTY HELPSTRING)
    if(_fefw_a2b_doc STREQUAL "Link the ASTC -> BC7 transcoder of tools/textures" OR
       _fefw_a2b_doc STREQUAL "Link the ASTC -> BC7 transcoder of tools/textures (OFF: no ISPC build and no sources)" OR
       _fefw_a2b_doc STREQUAL "NXRT_ASTC2BC7=OFF for one configure only")
        unset(NXRT_ASTC2BC7 CACHE)
    endif()
endif()
if(DEFINED NXRT_ASTC2BC7 AND NOT NXRT_ASTC2BC7)
    message(WARNING "NXRT_ASTC2BC7=OFF: built without the ASTC transcoder, most textures draw black. For diagnosis only; never measure or "
                    "ship such a build.")
elseif(NOT DEFINED NXRT_A2B_DIR AND NOT DEFINED NXRT_TOOLS_DIR AND
       NOT EXISTS "${FEFW_ROOT}/tools/textures/build/release/astc2bc7.lib" AND
       NOT EXISTS "${FEFW_ROOT}/tools/textures/third_party/astc-encoder/Source/astcenc.h")
    message(FATAL_ERROR "The ASTC transcoder is missing (no ISPC build in tools/textures/build/release and no sources in "
                        "tools/textures/third_party): without it most textures draw black. Run tools/textures/scripts/fetch_third_party.ps1 "
                        "in this checkout (a new worktree needs it too), then configure again.")
endif()
# Extra compiler flags for the runtime, its third-party code and fefw_main.cpp (not the lifted libraries: NX_EXTRA_FLAGS is theirs).
# build_fefw.ps1 passes the environment variable NX_RT_FLAGS on every configure. For a profile-guided, machine-specific runtime
# (docs/PGO.md, "The runtime"): -fprofile-instr-generate, then -fprofile-instr-use=<file> /clang:-march=native.
set(FEFW_RT_FLAGS "" CACHE STRING "extra compiler flags for the runtime and fefw_main.cpp")
if(FEFW_RT_FLAGS)
    separate_arguments(_fefw_rt_flags NATIVE_COMMAND "${FEFW_RT_FLAGS}")
    add_compile_options(${_fefw_rt_flags})
    if(FEFW_RT_FLAGS MATCHES "profile-instr-use")
        add_compile_options(-Wno-profile-instr-unprofiled -Wno-profile-instr-out-of-date -Wno-profile-instr-missing)
    endif()
    # A new profile under the same file name leaves NX_RT_FLAGS unchanged, so ninja would rebuild only the sources that changed and keep
    # the other objects from the old profile. Under ThinLTO lld-link then stops ("linking module flags 'ProfileSummary': IDs have
    # conflicting values"); without it the old objects simply keep the old profile. The profile's hash as a definition puts every
    # object on the new one, and the configure runs again when the file changes.
    if(FEFW_RT_FLAGS MATCHES "profile-instr-use=([^ ]+)")
        set(_fefw_rt_profile "${CMAKE_MATCH_1}")
        string(REPLACE "\"" "" _fefw_rt_profile "${_fefw_rt_profile}")
        if(EXISTS "${_fefw_rt_profile}")
            file(MD5 "${_fefw_rt_profile}" _fefw_rt_profile_md5)
            string(SUBSTRING "${_fefw_rt_profile_md5}" 0 16 _fefw_rt_profile_id)
            add_compile_definitions(NXRT_RT_PROFILE_ID=0x${_fefw_rt_profile_id})
            set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_fefw_rt_profile}")
            message(STATUS "fefw: runtime profile ${_fefw_rt_profile} (id ${_fefw_rt_profile_id})")
        endif()
    endif()
    message(STATUS "fefw: runtime flags ${FEFW_RT_FLAGS}")
endif()
add_subdirectory("${FEFW_RUNTIME_DIR}" runtime)
# an explicit OFF (above) holds for this configure only: the next one without -DNXRT_ASTC2BC7=OFF drops it and checks again
if(DEFINED CACHE{NXRT_ASTC2BC7} AND NOT NXRT_ASTC2BC7)
    set_property(CACHE NXRT_ASTC2BC7 PROPERTY HELPSTRING "NXRT_ASTC2BC7=OFF for one configure only")
endif()

# Release package (FEFW_RT_DLL=ON): no game code in anything built here. The runtime and the boot code become fefw_rt.dll (+ its import
# library fefw_rt.lib); ObeliskChamber.exe is linked on the player's PC from the libraries lifted out of their own dump and src/fefw_stub.cpp
# (tools/build/fefw_build.py in the package, with the bundled Zig). Nothing lifted is imported here.
# Declared here, before the FEFW_RT_DLL return below: build_fefw.ps1 passes both on every configure (used at "ThinLTO" further down).
option(FEFW_THINLTO "the lifted libraries hold ThinLTO bitcode (-flto=thin): link options for lld-link's ThinLTO" OFF)
set(FEFW_LTO_JOBS "" CACHE STRING "ThinLTO back-end jobs of the ObeliskChamber.exe link (empty: lld-link's default, one per physical core)")
option(FEFW_RT_DLL "build the runtime as fefw_rt.dll for the release package" OFF)
if(FEFW_RT_DLL AND NOT NXRT_ASTC2BC7)
    message(FATAL_ERROR "FEFW_RT_DLL=ON needs the ASTC transcoder (NXRT_ASTC2BC7=ON): without it desktop GPUs render most textures black")
endif()
if(FEFW_RT_DLL)
    add_library(fefw_rt SHARED src/fefw_main.cpp src/fefw_rt.def)
    target_include_directories(fefw_rt PRIVATE "${CMAKE_CURRENT_BINARY_DIR}" src)
    target_compile_definitions(fefw_rt PRIVATE FEFW_RT_DLL=1)
    add_dependencies(fefw_rt fefw_build_id)
    target_link_libraries(fefw_rt PRIVATE nxrt_game_ObeliskChamber nxrt_gfx nxrt user32)
    # no .pdb path in the DLL; low host allocations as for ObeliskChamber.exe (the guest ranges at 0x71_0000_0000 stay free)
    target_link_options(fefw_rt PRIVATE /HIGHENTROPYVA:NO /DEBUG:NONE /Brepro)
    target_compile_options(fefw_rt PRIVATE "-clang:-ffile-prefix-map=${FEFW_ROOT}=.")
    # NX_RT_FLAGS for a release DLL (docs/PGO.md, "A release runtime"): a profile and ThinLTO are fine, an instruction set is not (the release
    # also runs on CPUs without AVX or FMA3: fefw_build.py's compat variant). An instrumented DLL is for recording only and must never be packed.
    if(FEFW_RT_FLAGS MATCHES "march=|mcpu=|/arch:|-mavx|-mfma")
        message(FATAL_ERROR "fefw_rt.dll is for every player's PC: NX_RT_FLAGS must not name an instruction set (${FEFW_RT_FLAGS})")
    endif()
    if(FEFW_RT_FLAGS MATCHES "profile-instr-generate")
        message(WARNING "fefw_rt.dll is instrumented (NX_RT_FLAGS ${FEFW_RT_FLAGS}): for recording a profile only, not for a release")
        # the profile runtime (clang_rt.profile*.lib) is a default library of instrumented objects; it lives next to the compiler
        get_filename_component(_fefw_llvm_bin "${CMAKE_CXX_COMPILER}" DIRECTORY)
        file(GLOB _fefw_clang_rt_dirs LIST_DIRECTORIES true "${_fefw_llvm_bin}/../lib/clang/*/lib/windows" "${_fefw_llvm_bin}/../lib/clang/*/lib/x86_64-pc-windows-msvc")
        foreach(d ${_fefw_clang_rt_dirs})
            if(IS_DIRECTORY "${d}")
                target_link_directories(fefw_rt PRIVATE "${d}")
            endif()
        endforeach()
    endif()
    # The profile the DLL is built with, for make-release.ps1's check against the profile's stamp (tools/perf/pgo_stamp.py, docs/PGO.md)
    if(FEFW_RT_FLAGS MATCHES "profile-instr-use=([^ ]+)")
        file(WRITE "${CMAKE_BINARY_DIR}/rt_profile.txt" "${CMAKE_MATCH_1}\n")
    else()
        file(REMOVE "${CMAKE_BINARY_DIR}/rt_profile.txt")
    endif()
    # -flto=thin in NX_RT_FLAGS: the runtime's objects are bitcode and lld-link optimises across them at this link
    if(FEFW_RT_FLAGS MATCHES "-flto")
        if(NOT CMAKE_LINKER MATCHES "lld-link")
            message(FATAL_ERROR "-flto in NX_RT_FLAGS needs lld-link as the linker (CMAKE_LINKER is ${CMAKE_LINKER})")
        endif()
        target_link_options(fefw_rt PRIVATE "/lldltocache:${CMAKE_BINARY_DIR}/lto-cache")
        if(FEFW_LTO_JOBS)
            target_link_options(fefw_rt PRIVATE "/opt:lldltojobs=${FEFW_LTO_JOBS}")
        endif()
        message(STATUS "fefw_rt: ThinLTO link (cache ${CMAKE_BINARY_DIR}/lto-cache)")
    endif()
    add_custom_command(TARGET fefw_rt POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${FEFW_RUNTIME_DIR}/assets/fonts/DejaVuSans.ttf" "$<TARGET_FILE_DIR:fefw_rt>/fonts/DejaVuSans.ttf")
    foreach(dll ${NXRT_A2B_DLLS})
        add_custom_command(TARGET fefw_rt POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_if_different "${dll}" "$<TARGET_FILE_DIR:fefw_rt>")
    endforeach()
    return()
endif()

set(FEFW_LIBS "")
foreach(m main sdk subsdk0 subsdk1 subsdk2 rtld)
    add_library(fefw_${m} STATIC IMPORTED GLOBAL)
    set_target_properties(fefw_${m} PROPERTIES IMPORTED_LOCATION "${FEFW_LIB_DIR}/fefw_${m}.lib")
    list(APPEND FEFW_LIBS fefw_${m})
endforeach()

# src/fefw_hle.cpp: native routines the lifted code calls (recomp/games/fefw/config.py inline_replace, e.g. nx_hle_zstd_multiframe).
# The release package compiles it at its own link step (game-build/release/fefw_build.py); this build needs it here too, with the
# runtime's zstd (nxrt_zstd) for its decoder.
add_executable(fefw src/fefw_main.cpp src/fefw_hle.cpp res/fefw.rc)
# fefw_hle.cpp's culling tests follow the lifted code's fused multiply-adds: the lifted libraries of this build are compiled with -mfma
# (recomp/games/fefw/CMakeLists.txt), so this file is too; without it each of them would be a call into the CRT's fmaf.
set_source_files_properties(src/fefw_hle.cpp PROPERTIES COMPILE_OPTIONS "-mfma")
# fefw_hle.cpp's addresses of main are those of the build the libraries were lifted from (src/fefw_hle_build.h): its build ID, which the
# lift writes beside them (recomp/games/fefw/CMakeLists.txt). Libraries lifted before that file existed are update 131072's.
set(FEFW_MAIN_BUILD "DB93B0125F4850601D61C3EDDE012F8EB2ECFE77")
if(EXISTS "${FEFW_LIB_DIR}/main.build")
    file(STRINGS "${FEFW_LIB_DIR}/main.build" FEFW_MAIN_BUILD LIMIT_COUNT 1)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${FEFW_LIB_DIR}/main.build")
else()
    message(WARNING "fefw: no ${FEFW_LIB_DIR}/main.build (libraries lifted before it existed, or not lifted yet): fefw_hle.cpp takes update "
                    "131072's addresses. Configure again after a lift of another build.")
endif()
# on the whole target: fefw_main.cpp reads kMainBuild from the same header, to refuse another build's main at start-up
target_compile_definitions(fefw PRIVATE "FEFW_BUILD_${FEFW_MAIN_BUILD}")
# The symbol names the build, so a library and a stale HLE selector cannot link.
# Older source builds have no inventory. Leave it empty for them.
set(hooks_ready "${FEFW_LIB_DIR}/main.hooks.ready")
if(EXISTS "${hooks_ready}")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${hooks_ready}")
    file(STRINGS "${hooks_ready}" hooks_build LIMIT_COUNT 1)
    if(NOT hooks_build STREQUAL FEFW_MAIN_BUILD OR NOT EXISTS "${FEFW_LIB_DIR}/main.build" OR
       NOT EXISTS "${FEFW_LIB_DIR}/fefw_main.lib" OR NOT EXISTS "${FEFW_LIB_DIR}/main.hooks.cpp" OR
       NOT "${hooks_ready}" IS_NEWER_THAN "${FEFW_LIB_DIR}/fefw_main.lib" OR
       NOT "${hooks_ready}" IS_NEWER_THAN "${FEFW_LIB_DIR}/main.hooks.cpp")
        message(FATAL_ERROR "Stale renderer hook record. Finish building fefw_main in ${FEFW_LIB_DIR} before linking the game.")
    endif()
    target_compile_definitions(fefw PRIVATE "FEFW_MAIN_HOOKS=fefw_main_hooks_${FEFW_MAIN_BUILD}")
elseif(EXISTS "${FEFW_LIB_DIR}/main.hooks.cpp")
    message(FATAL_ERROR "Incomplete renderer hook build. Rebuild fefw_main in ${FEFW_LIB_DIR} before linking the game.")
endif()
# The target and this folder keep the name fefw (build scripts and build folders point at them); the program is ObeliskChamber.exe.
set_target_properties(fefw PROPERTIES OUTPUT_NAME "ObeliskChamber")
set_source_files_properties(res/fefw.rc PROPERTIES OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/res/fefw.manifest;${CMAKE_CURRENT_SOURCE_DIR}/res/fefw.ico")
target_include_directories(fefw PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
add_dependencies(fefw fefw_build_id)
target_link_libraries(fefw PRIVATE ${FEFW_LIBS} nxrt_game_ObeliskChamber nxrt_gfx nxrt nxrt_zstd)
# As pkp.exe: a linker map next to the exe (host frames get names), a big main stack (lifted code nests deeply), low host allocations so
# the guest ranges at 0x71_0000_0000 and up stay free. res/fefw.rc carries the manifest (UTF-8 code page).
target_link_options(fefw PRIVATE /MAP /STACK:134217728 /HIGHENTROPYVA:NO /DEBUG /MANIFEST:NO)
# ThinLTO (docs/PGO.md, "ThinLTO"): lifted libraries compiled with -flto=thin (in NX_EXTRA_FLAGS) hold LLVM bitcode, and lld-link optimises
# and inlines across all of them (and across the shards of each module) when it links ObeliskChamber.exe. build_fefw.ps1 sets FEFW_THINLTO from
# NX_EXTRA_FLAGS on every configure. The cache makes a re-link after a small change fast; FEFW_LTO_JOBS limits the parallel back ends
# (empty: one per physical core), which bounds the link's memory.
if(FEFW_THINLTO)
    if(NOT CMAKE_LINKER MATCHES "lld-link")
        message(FATAL_ERROR "FEFW_THINLTO needs lld-link as the linker (CMAKE_LINKER is ${CMAKE_LINKER}); link.exe cannot read LLVM bitcode")
    endif()
    target_link_options(fefw PRIVATE "/lldltocache:${CMAKE_BINARY_DIR}/lto-cache")
    if(FEFW_LTO_JOBS)
        target_link_options(fefw PRIVATE "/opt:lldltojobs=${FEFW_LTO_JOBS}")
    endif()
    message(STATUS "fefw: ThinLTO link (cache ${CMAKE_BINARY_DIR}/lto-cache, jobs ${FEFW_LTO_JOBS})")
endif()
# Profile-guided builds (docs/PGO.md): lifted libraries built with -fprofile-instr-generate name LLVM's profile runtime (clang_rt.profile*.lib) as a
# default library; it lives in clang's resource folder next to the compiler. Harmless for other builds (nothing there is named otherwise).
get_filename_component(_fefw_llvm_bin "${CMAKE_CXX_COMPILER}" DIRECTORY)
file(GLOB _fefw_clang_rt_dirs LIST_DIRECTORIES true "${_fefw_llvm_bin}/../lib/clang/*/lib/windows" "${_fefw_llvm_bin}/../lib/clang/*/lib/x86_64-pc-windows-msvc")
foreach(d ${_fefw_clang_rt_dirs})
    if(IS_DIRECTORY "${d}")
        target_link_directories(fefw PRIVATE "${d}")
    endif()
endforeach()

# The shared-font fallback (runtime src/services/pl.cpp looks in fonts\ next to the exe) and the ASTC decoder DLLs when the transcoder is in.
add_custom_command(TARGET fefw POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_if_different
    "${FEFW_RUNTIME_DIR}/assets/fonts/DejaVuSans.ttf" "$<TARGET_FILE_DIR:fefw>/fonts/DejaVuSans.ttf")
# The site list the libraries were lifted with (recomp/games/fefw/CMakeLists.txt), for the runtime's hook checks.
if(EXISTS "${FEFW_LIB_DIR}/main.sites")
    add_custom_command(TARGET fefw POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${FEFW_LIB_DIR}/main.sites" "$<TARGET_FILE_DIR:fefw>/ObeliskChamber.sites")
endif()
foreach(dll ${NXRT_A2B_DLLS})
    add_custom_command(TARGET fefw POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_if_different "${dll}" "$<TARGET_FILE_DIR:fefw>")
endforeach()
