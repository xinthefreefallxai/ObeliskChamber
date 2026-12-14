// SPDX-License-Identifier: GPL-3.0-or-later
// fncheck_runner only (-DFNC_MODULE_LIB): definitions a game's lifted main expects from the game exe, as in
// recomp/games/fefw/link_check.cpp. No flat function table, so every guest call goes through call_indirect (runner.cpp), and
// each nx_hle_* body (game-build/fefw/src/fefw_hle.cpp) runs the original lifted code, which is what Unicorn runs too.
// To test a native body against Unicorn instead, build with -DFNC_REAL_HLE=<names> and the sources that define them
// (-DFNC_HLE_SOURCES, see CMakeLists.txt): each name listed drops its stub here (FNC_REAL_<name>).
#include <nxrecomp/ctx.h>

extern "C" {
uint32_t *nx_fn_flat = nullptr;
uint64_t nx_fn_flat_n = 0;
uintptr_t nx_fn_flat_host = 0;
#ifndef FNC_REAL_nx_hle_zstd_multiframe
void nx_hle_zstd_multiframe(Ctx *c, void (*orig)(Ctx *)) { orig(c); }
#endif
#ifndef FNC_REAL_nx_hle_cull_view_box
void nx_hle_cull_view_box(Ctx *c, void (*orig)(Ctx *)) { orig(c); }
#endif
#ifndef FNC_REAL_nx_hle_cull_cylinder_box
void nx_hle_cull_cylinder_box(Ctx *c, void (*orig)(Ctx *)) { orig(c); }
#endif
#ifndef FNC_REAL_nx_hle_cull_screen_area
void nx_hle_cull_screen_area(Ctx *c, void (*orig)(Ctx *)) { orig(c); }
#endif
#ifndef FNC_REAL_nx_hle_cull_occlusion_box
void nx_hle_cull_occlusion_box(Ctx *c, void (*orig)(Ctx *)) { orig(c); }
#endif
#ifndef FNC_REAL_nx_hle_cull_depth_tiles
void nx_hle_cull_depth_tiles(Ctx *c, void (*orig)(Ctx *)) { orig(c); }
#endif
#ifndef FNC_REAL_nx_hle_cull_visibility_job
void nx_hle_cull_visibility_job(Ctx *c, void (*orig)(Ctx *)) { orig(c); }
#endif
#ifndef FNC_REAL_nx_hle_cull_range
void nx_hle_cull_range(Ctx *c, void (*orig)(Ctx *)) { orig(c); }
#endif
#ifndef FNC_REAL_nx_hle_object_pass_a
void nx_hle_object_pass_a(Ctx *c, void (*orig)(Ctx *)) { orig(c); }
#endif
#ifndef FNC_REAL_nx_hle_object_pass_b
void nx_hle_object_pass_b(Ctx *c, void (*orig)(Ctx *)) { orig(c); }
#endif
#ifndef FNC_REAL_nx_hle_object_pass_c
void nx_hle_object_pass_c(Ctx *c, void (*orig)(Ctx *)) { orig(c); }
#endif
#ifndef FNC_REAL_nx_hle_physx_raycast
void nx_hle_physx_raycast(Ctx *c, void (*orig)(Ctx *)) { orig(c); }
#endif
#ifndef FNC_REAL_nx_hle_physx_raycast_inflated
void nx_hle_physx_raycast_inflated(Ctx *c, void (*orig)(Ctx *)) { orig(c); }
#endif
#ifndef FNC_REAL_nx_hle_g3d_bone_axes
void nx_hle_g3d_bone_axes(Ctx *c, void (*orig)(Ctx *)) { orig(c); }
#endif
#ifndef FNC_REAL_nx_hle_lod_pick
void nx_hle_lod_pick(Ctx *c, void (*orig)(Ctx *)) { orig(c); }
#endif
#ifndef FNC_REAL_nx_hle_g3d_euler_rows
void nx_hle_g3d_euler_rows(Ctx *c, void (*orig)(Ctx *)) { orig(c); }
#endif
#ifndef FNC_REAL_nx_hle_sa_allocate_aligned
void nx_hle_sa_allocate_aligned(Ctx *c, void (*orig)(Ctx *)) { orig(c); }
#endif
#ifndef FNC_REAL_nx_hle_sa_free
void nx_hle_sa_free(Ctx *c, void (*orig)(Ctx *)) { orig(c); }
#endif
#ifndef FNC_REAL_nx_hle_sa_reallocate
void nx_hle_sa_reallocate(Ctx *c, void (*orig)(Ctx *)) { orig(c); }
#endif
#ifndef FNC_REAL_nx_hle_sa_get_size_of
void nx_hle_sa_get_size_of(Ctx *c, void (*orig)(Ctx *)) { orig(c); }
#endif
#ifndef FNC_REAL_nx_hle_job_group_invoke
void nx_hle_job_group_invoke(Ctx *c, void (*orig)(Ctx *)) { orig(c); }
#endif
#ifndef FNC_REAL_nx_hle_job_drain
void nx_hle_job_drain(Ctx *c, void (*orig)(Ctx *)) { orig(c); }
#endif
#ifndef FNC_REAL_nx_hle_job_wait
void nx_hle_job_wait(Ctx *c, void (*orig)(Ctx *)) { orig(c); }
#endif
#ifndef FNC_REAL_nx_hle_atk_sound_update
void nx_hle_atk_sound_update(Ctx *c, void (*orig)(Ctx *)) { orig(c); }
#endif
}
