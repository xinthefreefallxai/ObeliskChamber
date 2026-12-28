# SPDX-License-Identifier: GPL-3.0-or-later
# The Fire Emblem: Fortune's Weave game module (docs/GAME_BOUNDARY.md, ObeliskChamber_game.h). Libraries, each a superset of the one before:
#   nxrt_game_ObeliskChamber_data   identity, file names (pure data; the launcher links it)
#   nxrt_game_ObeliskChamber_core   + title facts (links nxrt)
#   nxrt_game_ObeliskChamber        + play-mode hooks (links nxrt_gfx; only with NXRT_BUILD_GFX). ObeliskChamber.exe links this one.
set(_oc "${CMAKE_CURRENT_SOURCE_DIR}")
set(_rt "${PROJECT_SOURCE_DIR}")

add_library(nxrt_game_ObeliskChamber_data STATIC "${_oc}/ObeliskChamber_data.cpp")
target_include_directories(nxrt_game_ObeliskChamber_data PUBLIC "${_rt}/include" "${_rt}/games" "${_oc}")
target_compile_features(nxrt_game_ObeliskChamber_data PUBLIC cxx_std_20)

add_library(nxrt_game_ObeliskChamber_core STATIC "${_oc}/ObeliskChamber_core.cpp")
target_link_libraries(nxrt_game_ObeliskChamber_core PUBLIC nxrt_game_ObeliskChamber_data nxrt)

if(TARGET nxrt_gfx)
    add_library(nxrt_game_ObeliskChamber STATIC "${_oc}/ObeliskChamber_game.cpp" "${_oc}/ObeliskChamber_play.cpp" "${_oc}/ObeliskChamber_frame.cpp" "${_oc}/ObeliskChamber_realstep.cpp" "${_oc}/ObeliskChamber_detail.cpp" "${_oc}/ObeliskChamber_res.cpp" "${_oc}/ObeliskChamber_twprobe.cpp" "${_oc}/ObeliskChamber_atkprobe.cpp" "${_oc}/ObeliskChamber_own_scene.cpp" "${_oc}/ObeliskChamber_own_passes.cpp" "${_oc}/ObeliskChamber_own_guard.cpp" "${_oc}/ObeliskChamber_own_reader.cpp" "${_oc}/ObeliskChamber_own_materials.cpp" "${_oc}/ObeliskChamber_own_characters.cpp" "${_oc}/ObeliskChamber_own_lighting.cpp" "${_oc}/ObeliskChamber_own_surroundings.cpp" "${_oc}/ObeliskChamber_own_cubes.cpp" "${_oc}/ObeliskChamber_own_effects.cpp" "${_oc}/ObeliskChamber_own_particles.cpp" "${_oc}/ObeliskChamber_own_moves.cpp" "${_oc}/ObeliskChamber_own_crowd.cpp" "${_oc}/ObeliskChamber_own_sheet.cpp" "${_oc}/ObeliskChamber_prompts.cpp" "${_oc}/ObeliskChamber_own_steps.cpp"
                "${_oc}/ObeliskChamber_menu.cpp" "${_oc}/ObeliskChamber_wide.cpp" "${_oc}/ObeliskChamber_mouse.cpp" "${_oc}/ObeliskChamber_sysmenu.cpp" "${_oc}/ObeliskChamber_optmenu.cpp" "${_oc}/ObeliskChamber_saveslot.cpp" "${_oc}/ObeliskChamber_modmenu.cpp" "${_oc}/ObeliskChamber_msg.cpp" "${_oc}/ObeliskChamber_crowd.cpp" "${_oc}/ObeliskChamber_camera.cpp" "${_oc}/ObeliskChamber_shake.cpp" "${_oc}/ObeliskChamber_filecache.cpp" "${_oc}/ObeliskChamber_build.cpp"
                "${_oc}/ObeliskChamber_achieve.cpp")
    target_include_directories(nxrt_game_ObeliskChamber PUBLIC "${_rt}/src/gfx" "${_rt}/src/gfx/play")
    target_link_libraries(nxrt_game_ObeliskChamber PUBLIC nxrt_game_ObeliskChamber_core nxrt_gfx recomp_achievements)
    if(NXRT_BUILD_TESTS AND WIN32)   # our own renderer on a snapshot of the game's memory; the guest's addresses must be free
        add_executable(own_offline "${_oc}/ObeliskChamber_own_offline.cpp")
        target_link_libraries(own_offline PRIVATE nxrt_game_ObeliskChamber)
        target_link_options(own_offline PRIVATE /MAP /STACK:67108864 /HIGHENTROPYVA:NO /DEBUG)
    endif()
endif()

# Recomp Achievements (Ripalda, github.com/elripalda/RecompAchievements; third_party/recomp_achievements/README.md): the events side only
# (rl_achievements.c, cJSON, rcheevos' runtime and util), as its sdk/CMakeLists.txt builds it without the RetroAchievements part.
if(TARGET nxrt_gfx)
    set(_ra "${_rt}/third_party/recomp_achievements")
    file(GLOB _ra_rc "${_ra}/third_party/rcheevos/src/runtime/*.c" "${_ra}/third_party/rcheevos/src/util/*.c")
    add_library(recomp_achievements STATIC "${_ra}/src/rl_achievements.c" "${_ra}/src/rl_ra_stub.c" "${_ra}/third_party/cjson/cJSON.c" ${_ra_rc})
    target_include_directories(recomp_achievements PUBLIC "${_ra}/include"
        PRIVATE "${_ra}/third_party/rcheevos/include" "${_ra}/third_party/rcheevos/src" "${_ra}/third_party/cjson")
    target_compile_definitions(recomp_achievements PRIVATE RC_DISABLE_LUA _CRT_SECURE_NO_WARNINGS)
    if(CMAKE_C_COMPILER_ID MATCHES "Clang")
        target_compile_options(recomp_achievements PRIVATE -Wno-macro-redefined)   # rl_achievements.c defines WIN32_LEAN_AND_MEAN again
    endif()
    if(NOT WIN32)
        find_package(Threads REQUIRED)
        target_link_libraries(recomp_achievements PUBLIC Threads::Threads m)
    endif()
endif()
