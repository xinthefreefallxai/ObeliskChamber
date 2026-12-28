# SPDX-License-Identifier: GPL-3.0-or-later
"""Per-game configuration of Fire Emblem: Fortune's Weave (Nintendo Switch 2, title 04007EF01F8AE000).

Supported builds of main are listed in BUILDS (build id -> version). Each has a folder builds/<build id>/ with its hook sites (main.sites),
hot list (hot.txt) and inline edges (inline.txt); the addresses of main below are 131072's, and BUILD_ADDRESSES maps them for the other
builds. The lifter picks the build from main's build ID (Config.for_input). main is ZBIC-compressed (NSO flag bit 7, a patched zstd) on
the console; the lifter and the runtime read the uncompressed NSO made from it (segment hashes unchanged). The other five modules are the
same in both builds.
Modules: main at 0x7100000000; sdk (nnSdk 22.2.0), subsdk0 (dlss: NVIDIA DLSS/DLAA for NVN2), subsdk1 (cuda: NVIDIA CUDA 12.9),
subsdk2 (movie: nn::movie) and rtld in the runtime's SDK module region (nxrt/memory.h: kSdkBase up to kHeapBase). sdk, subsdk0 and
rtld sit where Pokopia has them; the subsdk modules are 1 GiB apart from 0x7600000000.
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
from nxrecomp.config import GameConfig, ModuleSpec          # noqa: E402

BUILDS = {
    'DB93B0125F4850601D61C3EDDE012F8EB2ECFE77': '131072',
    'BDE67CF40E0FE77113188F3AA9D01DD545C6B536': '1.2.0',
}
BUILD_BASE = 'DB93B0125F4850601D61C3EDDE012F8EB2ECFE77'      # the build the addresses of main in Config are written for

# For each other build: main's addresses in Config.inline_replace, Config.native_absorbs and Config.nvlocal_plain (131072's) -> that build's. Found by matching
# the two builds' functions (the first instruction words of each inline_replace entry are checked by the lifter as for 131072).
BUILD_ADDRESSES = {
    'BDE67CF40E0FE77113188F3AA9D01DD545C6B536': {
        0x71000c6a60: 0x71000c6a60,   # nx_hle_zstd_multiframe
        0x71019786c0: 0x71019a7fc0,   # nx_hle_cull_view_box
        0x7101980580: 0x71019afe80,   # nx_hle_cull_cylinder_box
        0x7101978d50: 0x71019a8650,   # nx_hle_cull_screen_area
        0x710196c9e0: 0x710199c2e0,   # nx_hle_cull_occlusion_box
        0x710196d100: 0x710199ca00,   # nx_hle_cull_depth_tiles
        0x710197ee60: 0x71019ae760,   # nx_hle_cull_visibility_job
        0x7100a83340: 0x7100a89320,   # nx_hle_cull_range
        0x7100a9d840: 0x7100aa3820,   # nx_hle_object_pass_a
        0x7100a9e0c0: 0x7100aa40a0,   # nx_hle_object_pass_b
        0x7100a9ea60: 0x7100aa4a40,   # nx_hle_object_pass_c
        0x7100525000: 0x7100525000,   # nx_hle_physx_raycast
        0x7100524940: 0x7100524940,   # nx_hle_physx_raycast_inflated
        0x71005f4620: 0x71005f4620,   # nx_hle_g3d_bone_axes
        0x71005f0bc0: 0x71005f0bc0,   # nx_hle_g3d_euler_rows
        0x7100aadbe0: 0x7100ab3bc0,   # nx_hle_lod_pick
        0x7100a9bb60: 0x7100aa1b40,   # nx_hle_job_group_invoke
        0x710197e6e0: 0x71019adfe0,   # nx_hle_job_drain
        0x710197e800: 0x71019ae100,   # nx_hle_job_wait
        0x7100280a00: 0x7100280a00,   # nx_hle_atk_sound_update
        0x7100a831a0: 0x7100a89180,   # native_absorbs: the per-object visibility check
        0x71019434a0: 0x7101972720,   # nvlocal_plain: the capture setup
        0x710194acc0: 0x7101979f40,   # nvlocal_plain: the per-frame corner read
    },
}
MAIN_LO, MAIN_HI = 0x7100000000, 0x7500000000                # main's addresses (the next module, sdk, is at 0x7500000000)


def nso_build_id(path):
    """The first 20 bytes of an NSO's build ID (header +0x40) as upper-case hex, or None when the file is not an NSO."""
    try:
        with open(path, 'rb') as f:
            head = f.read(0x60)
    except OSError:
        return None
    return head[0x40:0x54].hex().upper() if len(head) == 0x60 and head[:4] == b'NSO0' else None


class Config(GameConfig):
    name = 'fefw'
    title_id = '04007EF01F8AE000'
    version = '131072'            # title version of the update (the display version is not in the ExeFS)
    build_id = 'DB93B0125F4850601D61C3EDDE012F8EB2ECFE77'       # of main (first 20 bytes; the rest of the 32-byte field is zero)
    modules = [
        ModuleSpec('main', 0x7100000000, 'main'),
        ModuleSpec('sdk', 0x7500000000, 'sdk'),
        ModuleSpec('subsdk0', 0x7600000000, 'subsdk0'),
        ModuleSpec('subsdk1', 0x7640000000, 'subsdk1'),
        ModuleSpec('subsdk2', 0x7680000000, 'subsdk2'),
        ModuleSpec('rtld', 0x7700000000, 'rtld'),
    ]
    overrides = {}
    # nxrecomp/opt.py (perf/codegen; fewer and shorter x86 instructions, the same guest behaviour): NZCV in function locals, and
    # scalar results written to a V register as one whole-register store (perf/codegen2: every V register write), and x8..x17 in
    # function locals in functions that make calls ('tregs', opt.temps_local: AAPCS64 temporaries, not written back at calls and
    # returns). tregs changes the control flow clang sees in ~40 % of the functions it touches: build PGO with a profile of tregs code.
    # 'loopbar': a compiler memory barrier on every loop back edge (lift/a64.py Fn.jump), so a polling loop re-reads guest memory each pass
    # once flags and temporaries live in locals (big win #7, after Savage Wind's boot hang). No instruction is emitted.
    # 'nvlocal': x19..x28 in function locals, never synced with the context at calls (opt.callee_saved_local; PR 331: laptop two
    # batches areas 1 / 3 / 5 +2.8..+4.4 %, desktop area 1 +2.5 %, ranges apart; exe -6 %). NXRECOMP_OPT without it turns it off.
    opt = ('flags', 'vstore', 'tregs', 'loopbar', 'nvlocal')
    # the two callers of the region attachment's getRTTI (main 0x1b450) that portrait_full's full_rtti_wrap (runtime
    # ObeliskChamber_wide.cpp, through the function table) reads x19 / x24 of: the capture setup and the per-frame corner read
    nvlocal_plain = (0x71019434a0, 0x710194acc0)
    # nnSdk 22.2.0's C string routines run natively (cxx.h hle_*; same results, checked against the lifted routines by
    # recomp/tests/hle_libc_test.cpp). Address: (body, the routine's first instruction words).
    inline_replace = {
        0x75007bbc80: ('nx::hle_memmove(c);', (0x8b020024, 0x8b020005, 0xf102005f, 0x540007a8)),   # __memcpy_aarch64 (overlap-safe)
        0x750078df20: ('nx::hle_memmove(c);', (0xeb01001f, 0x54000ba0, 0x8b020028, 0xeb00011f)),   # memmove
        0x750078e1e0: ('nx::hle_memset(c);', (0xb40006c2, 0x8b020008, 0x39000001, 0x381ff101)),    # memset
        0x75007a6c20: ('nx::hle_strlen(c);', (0xaa0003e8, 0xf240081f, 0x54000560, 0x39400008)),    # strlen
        0x75007bc140: ('nx::hle_memcmp(c);', (0xb4000162, 0x4a000028, 0x92400908, 0xb4000168)),    # memcmp
        0x75007bc240: ('nx::hle_strcmp(c);', (0x4a000028, 0x92400908, 0xb4000288, 0x39400008)),    # strcmp
        # main's zstd 1.5.x ZSTD_decompressMultiFrame (loading / area changes): native zstd, the lifted original as the fallback
        # (game-build/fefw/src/fefw_hle.cpp; FEFW_HLE_ZSTD=0 turns it off)
        0x71000c6a60: ('nx_hle_zstd_multiframe(c, NX_ORIG);', (0xd503237f, 0xd10483ff, 0xa90c7bfd, 0xa90d6ffc)),
        # main's two hottest culling tests (box against a view volume, box against a cylinder; leaf functions that return 0 / 1):
        # native versions behind FEFW_HLE_CULL (unset / 0: the lifted originals, 1: native, 2: both, compared into
        # cull_verify.log; game-build/fefw/src/fefw_hle.cpp)
        0x71019786c0: ('nx_hle_cull_view_box(c, NX_ORIG);', (0xad400420, 0xb940f408, 0x34000288, 0x3dc00402)),
        0x7101980580: ('nx_hle_cull_cylinder_box(c, NX_ORIG);', (0x3942c008, 0x36000608, 0x3dc01c07, 0xad400021)),
        # three more culling leaves of main (on-screen area of a box, a box against the coarse depth tiles, and that tile test): native
        # versions behind FEFW_HLE_CULL_SCREEN (unset / 1: native, 0: the lifted originals, 2: both, compared into cull_verify.log;
        # game-build/fefw/src/fefw_hle.cpp)
        0x7101978d50: ('nx_hle_cull_screen_area(c, NX_ORIG);', (0xad400025, 0xad448c04, 0x4f859086, 0xad458801)),
        0x710196c9e0: ('nx_hle_cull_occlusion_box(c, NX_ORIG);', (0x3dc00020, 0x3dc00802, 0xaa0003e8, 0x6e20e441)),
        0x710196d100: ('nx_hle_cull_depth_tiles(c, NX_ORIG);', (0x39405028, 0x36000068, 0x2a1f03e0, 0xd65f03c0)),
        # the two loops that run those tests over the scene's objects (the visibility job and range culling): native behind
        # FEFW_HLE_CULL_LOOPS (unset / 1; 0: the lifted originals; game-build/fefw/src/fefw_hle.cpp)
        0x710197ee60: ('nx_hle_cull_visibility_job(c, NX_ORIG);', (0xd503237f, 0xa9ba7bfd, 0xa9016ffc, 0xa90267fa)),
        0x7100a83340: ('nx_hle_cull_range(c, NX_ORIG);', (0xd503237f, 0xd10203ff, 0xa9027bfd, 0xa9036ffc)),
        # the three per-frame passes over each world object: native behind FEFW_HLE_OBJECT_PASSES (unset / 1; 0: the lifted originals;
        # game-build/fefw/src/fefw_hle.cpp)
        0x7100a9d840: ('nx_hle_object_pass_a(c, NX_ORIG);', (0xd503237f, 0xa9bd7bfd, 0xf9000bf5, 0xa9024ff4)),
        0x7100a9e0c0: ('nx_hle_object_pass_b(c, NX_ORIG);', (0xd503237f, 0xa9be7bfd, 0xa9014ff4, 0x910003fd)),
        0x7100a9ea60: ('nx_hle_object_pass_c(c, NX_ORIG);', (0xd503237f, 0xa9bd7bfd, 0xf9000bf5, 0xa9024ff4)),
        # PhysX's AABB tree walk for a ray (scene queries): native behind FEFW_HLE_PHYSX_RAYCAST (unset / 1; 0: the lifted original;
        # game-build/fefw/src/fefw_hle.cpp)
        0x7100525000: ('nx_hle_physx_raycast(c, NX_ORIG);', (0xd503237f, 0xfc190fe8, 0xa9017bfd, 0xa9026ffc)),
        0x7100524940: ('nx_hle_physx_raycast_inflated(c, NX_ORIG);', (0xd503237f, 0xfc190fe8, 0xa9017bfd, 0xa9026ffc)),   # swept shapes: FEFW_HLE_PHYSX_SWEEP (0: lifted)
        # nn::g3d linked into main: each bone's axes from two of them (cross product, normalised): native behind FEFW_HLE_G3D_BONES (unset / 1; 0:
        # the lifted original; game-build/fefw/src/fefw_hle.cpp)
        0x71005f4620: ('nx_hle_g3d_bone_axes(c, NX_ORIG);', (0x79401408, 0x34001488, 0xd503237f, 0xd10203ff)),
        # nn::g3d linked into main: each bone's rotation rows from Euler angles (the library's sine and cosine): native behind
        # FEFW_HLE_G3D_EULER (unset / 1; 0: the lifted original; game-build/fefw/src/fefw_hle.cpp)
        0x71005f0bc0: ('nx_hle_g3d_euler_rows(c, NX_ORIG);', (0x7940c80a, 0xb400148a, 0x6dbe2beb, 0x6d0123e9)),
        # Per-group LOD level pick (box from parts, screen height of its corners or distance, threshold walk): native behind
        # FEFW_HLE_LOD_PICK (unset / 1; 0: the lifted original). Callers: the serial update and its parallel-for job.
        0x7100aadbe0: ('nx_hle_lod_pick(c, NX_ORIG);', (0xd503237f, 0xa9ba7bfd, 0xf9000bfb, 0xa90267fa)),
        # nnSdk's nn::mem::StandardAllocator: requests of 64 bytes or less from native slots (FEFW_HLE_SMALL_ALLOC=0: off), the rest
        # to the lifted originals (game-build/fefw/src/fefw_hle.cpp). Allocate(size) is two instructions (alignment 16, then a branch to
        # Allocate(size, alignment)), so it needs no entry of its own.
        0x750015d330: ('nx_hle_sa_allocate_aligned(c, NX_ORIG);', (0xd503237f, 0xa9bc7bfd, 0xf9000bf7, 0xa90257f6)),   # Allocate(size, alignment)
        0x750015d480: ('nx_hle_sa_free(c, NX_ORIG);', (0xd503237f, 0xd100c3ff, 0xa9017bfd, 0xa9024ff4)),               # Free
        0x750015d520: ('nx_hle_sa_reallocate(c, NX_ORIG);', (0xb7f80882, 0xd503237f, 0xd10103ff, 0xa9017bfd)),         # Reallocate
        0x750015d810: ('nx_hle_sa_get_size_of(c, NX_ORIG);', (0xd503237f, 0xa9bd7bfd, 0xf9000bf5, 0xa9024ff4)),        # GetSizeOf
        # the world job system (game-build/fefw/src/fefw_hle.cpp): the group job's claim loop natively behind FEFW_HLE_JOB_GROUPS (0: the
        # lifted original; 1: same claims; unset / 2: one component per claim), and Drain / Wait timed (lifted originals) behind FEFW_HLE_JOB_STATS
        0x7100a9bb60: ('nx_hle_job_group_invoke(c, NX_ORIG);', (0xd503237f, 0xa9bc7bfd, 0xa9015ff8, 0xa90257f6)),   # GroupCallable::Invoke
        0x710197e6e0: ('nx_hle_job_drain(c, NX_ORIG);', (0xd503237f, 0xa9bc7bfd, 0xf9000bf7, 0xa90257f6)),          # JobContext::Drain
        0x710197e800: ('nx_hle_job_wait(c, NX_ORIG);', (0xd503237f, 0xa9bb7bfd, 0xf9000bf9, 0xa9025ff8)),           # JobContext::Wait
        # nn::atk BasicSound::Update: the lifted original, then (runtime [audio] positional, off by default) each 3D wave, sequence or stream sound's renderer
        # voices and listener-space position for the renderer (game-build/fefw/src/fefw_hle.cpp; reads guest memory only)
        0x7100280a00: ('nx_hle_atk_sound_update(c, NX_ORIG);', (0xd503237f, 0xd10243ff, 0xa9047bfd, 0xf9002bf9)),
    }
    # what two of those do themselves (game-build/fefw/src/fefw_hle.cpp): the occlusion test runs the depth tile test, the visibility job
    # the per-object visibility check
    native_absorbs = {
        0x710196c9e0: (0x710196d100,),
        0x710197ee60: (0x7100a831a0,),
    }
    # hot code packed together (guest entries from the perf push's profiles, hottest first; see hot.txt's header), per build
    hot_order = 'builds/%s/hot.txt' % BUILD_BASE
    # small hot callees copied into their hot callers' translation units (inline.txt's header), per build
    inline_edges = 'builds/%s/inline.txt' % BUILD_BASE
    # rtld's process entry (0x0): this rtld has an FDE there, Pokopia's has none; listed so discovery roots it either way
    extra_entries = {'rtld': [0x0]}
    patches = None

    def for_input(self, spec):
        """The build of main this lift is for: the input's own build ID when it is main, else that of the main next to it (the six NSOs
        of the dump are lifted from one folder). Its folder's lists and its addresses of main are used; another build stops the lift."""
        path = spec.get('path') or ''
        bid = nso_build_id(path)
        if bid not in BUILDS:
            bid = nso_build_id(os.path.join(os.path.dirname(path), 'main'))
        if bid not in BUILDS:
            raise SystemExit('fefw: %s: main %s is not a supported build (%s). Dump one of those versions of the game.'
                             % (path, 'has build ID %s, which' % bid if bid else 'cannot be read next to it, so the build',
                                ', '.join('%s %s' % (v, b) for b, v in BUILDS.items())))
        self.build_id, self.version = bid, BUILDS[bid]
        self.hot_order = 'builds/%s/hot.txt' % bid
        self.inline_edges = 'builds/%s/inline.txt' % bid
        if bid == BUILD_BASE:
            return
        moves = BUILD_ADDRESSES[bid]
        absorbed = [f for fs in self.native_absorbs.values() for f in fs]
        main = [a for a in list(self.inline_replace) + absorbed + list(self.nvlocal_plain) if MAIN_LO <= a < MAIN_HI]
        missing = [a for a in main if a not in moves]
        if missing:
            raise SystemExit('fefw: BUILD_ADDRESSES has no %s address for %s' % (self.version, ', '.join(hex(a) for a in missing)))
        move = lambda a: moves[a] if MAIN_LO <= a < MAIN_HI else a
        self.inline_replace = {move(a): v for a, v in self.inline_replace.items()}
        self.native_absorbs = {move(a): tuple(move(f) for f in fs) for a, fs in self.native_absorbs.items()}
        self.nvlocal_plain = tuple(move(a) for a in self.nvlocal_plain)
