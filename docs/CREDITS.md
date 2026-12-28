# Credits

This project stands on the work of others. Thank you.

## The original: fefw-recomp by Goldoire

**[fefw-recomp](https://github.com/Goldoire/fefw-recomp) by Goldoire** is the port itself and the reason this project exists.
Goldoire brought Fortune's Weave's code through the recompiler, made it run natively on PC, and built the features players use
every time they play. About 86% of the code in this repository is Goldoire's ([How much comes from where](#how-much-comes-from-where)).

When publishing the last version (0.2.0), Goldoire wrote that the repository would be deleted and that anyone is free to continue the
work. This repository does that: it was forked from a copy of the original at release 0.1.7 and later merged 0.2.0.

What Goldoire's fefw-recomp gives players (with its contributors, named below):

- The game running natively on Windows, with no emulator in between; Linux and Steam Deck through Proton
- 60 or 120 FPS modes, any output resolution, render scale and a temporal upscaler
- DLSS, FSR 3 and XeSS upscaling, and DLSS or FSR 3 frame generation, with files you supply
- Ultrawide (21:9, 32:9 or any wider shape): a wider view with the menus and HUD kept at 16:9 in the centre
- Windowed, borderless or fullscreen
- Keyboard, mouse (through the game's own mouse controls) or any controller, with matching button prompts
- An in-game settings overlay (**F1**)
- Every game language, DLC from your own dump and RomFS mods
- Movies, volume up to 200%, and the game's photos saved to an album folder
- A launcher that sets everything up from your dump, with nothing else to install, and updates itself

Its contributors: **Stellarznith** (DualSense haptic feedback, the F1 upscaler and frame generation status, translations),
**Aidan Kinzett** (the Linux package and starting the game through Steam's Proton or Wine, a clearer Set up error),
**Paulius (Kompas9)** (ultrawide fixes, torch shadows, storage-buffer reads, Vulkan layer handling), **Abubakar-ux** (the frame rate counter with frame generation) and **rushodian-jpg** (video memory budget and priorities,
texture memory gauges, reopening the sound device when it is lost, a write-watch fix), and everyone who filed issues and helped
test it.

## How much comes from where

Measured on 2026-12-05 (release 0.3.6) by the lines of the repository's own text files as `git blame` attributes them over
the full history (third-party folders, licence texts and lock files left out, 443,493 lines). Commits from Kompas9's and Stephen Jayakar's
forks count for those forks, whoever brought them in; other contributors' commits count in this fork's contributors row.

| | Lines | Share |
|---|---|---|
| The original fefw-recomp: Goldoire | 383,129 | 86.4% |
| The original fefw-recomp: its contributors (Stellarznith, Aidan Kinzett, Paulius / Kompas9, rushodian-jpg, Abubakar-ux) | 5,924 | 1.3% |
| [Kompas9's fork](https://github.com/Kompas9/fefw-recomp) (Paulius), changes brought in here | 407 | 0.1% |
| [Stephen Jayakar's fork](https://github.com/stephenjayakar/fefw-recomp), changes brought in here (4,457 of them two lists of hot function addresses) | 9,697 | 2.2% |
| Obelisk Chamber (this fork): its maintainer | 42,212 | 9.5% |
| Obelisk Chamber (this fork): contributors and changes brought in with their authors' commits (ranbinrang-rgb, Mi-Kel, metrist38) | 2,124 | 0.5% |

So about **87.7% of the code is the original's, 0.1% comes from Kompas9's fork, 2.2% from Stephen Jayakar's fork and about 10.0%
was added here**. By commits, not counting merges, the split is 85 from the original, 17 from Kompas9's fork, 64 from Stephen
Jayakar's fork, 561 from this fork's maintainer and 19 from its contributors. Lines are a rough measure of work: the original in
turn builds on the projects named below (its first commit holds their code too, so their share is inside the 87.7%), and Goldoire's
share shrinks a little each time a line is rewritten here, even when the rewrite is small. Techniques taken from other ports and mods
(written here, not copied) count as this fork's lines; they are credited below. The previous count (2026-11-17, release 0.3.0) was
94.1% original, 2.3% Stephen Jayakar's fork, 0.1% Kompas9's fork and 3.5% this fork.

## [Kompas9's fork](https://github.com/Kompas9/fefw-recomp) by Paulius (Kompas9)

After the original's last release, Paulius kept improving it in a fork of their own. These changes were brought in here with their
commits, so the history shows them as the author:
- Faster game code: the condition flags as a local of each translated function instead of four fields written to memory. Later
  replaced by Stephen Jayakar's version of the same idea (below), which goes further; this change was reverted for it.
- The game's alpha test (the hardware stage that hides see-through pixels, used by a dissolve effect) applied as a shader variant
  (`[nvn] alpha_test`).
- A shader fix for integer textures (four shaders that were read as float images, issue #89 of the original).
- GPU statistics counters written once per address (`[nvn] stat_counters`), saving render-thread time each frame.
- A D-pad for the tutorial's page-turn glyphs with a PlayStation or Xbox pad (`[fefw] pager_dpad`).
- The launcher names the Streamline files in the DLSS folder that the game does not use (NVIDIA's NGX can load stray ones).
- astc-encoder 5.7.1, and much quieter logs: no unknown-NVN-function list, Streamline plugin notes, libvpx line or RGB565 texture
  warnings at every start.

## [Stephen Jayakar's fork](https://github.com/stephenjayakar/fefw-recomp) by Stephen Jayakar

Stephen Jayakar measured and fixed the original's hitches and slow frames in a performance fork of their own (GPL-3.0). Those changes
are brought in here with Stephen Jayakar's commits, so the history shows Stephen Jayakar as the author, and each commit names the commit it came from:
<details>
<summary>What was brought in from Stephen Jayakar's fork</summary>

- An import freeze finds its pages from the heap's page table instead of VirtualQuery, which held the write tracker's lock for up
  to 85 ms: the 140 to 500 ms gameplay hitches next to a memory pool import (`[memory] freeze_table`).
- The same for the commit check of a pool slab.
- The next 64 MiB pool-copy chunk is made ahead on a worker thread instead of on the render thread at area arrivals
  (`[nvn] mirror_spare`).
- A GPU untile of a first upload no longer imports a 64 MiB pool chunk on the render thread (`[nvn] untile_import`), and texture
  stand-ins encode fewer levels (`[nvn] standin_encode_px`).
- The render thread's Vulkan calls made by a second thread (`[nvn] replay_threads`; on here with 6 or more CPU cores), handed over in batches,
  and a small cache of pipeline layouts (`[nvn] layout_cache`). On Stephen Jayakar's PC the busiest street's render-thread work went from 16.8 to
  about 14 ms a frame.
- Fewer GPU barriers, each behind its own setting (on here by default; full barriers on Intel): dispatches that share nothing run side by side
  (`[nvn] dispatch_barriers`), the game's own barriers kept only where they guard something (`[nvn] game_barriers`), runs of
  uniform-buffer updates with two barriers instead of two each (`[nvn] batch_ubo_updates`), feedback copies of only the sampled
  levels (`[nvn] feedback_levels`) and a read-only depth pass kept open (`[nvn] depth_ro_sticky`), with `[prof] gpu_stats` to
  measure them. On Stephen Jayakar's PC at 4K the GPU time per frame went from 15.1 to 10.9 ms with all five on.
- Less CPU spent between threads: the system-call counters kept per thread instead of in shared memory every thread writes,
  imports resolved in one lookup, command lists that reserve their size up front, a cheaper starvation guard
  (`[sched] starvation_lean`) and short spins before sleeping for chosen game threads only (`[kernel] spin_threads`).
- Texture streaming for area loads: textures without their data yet are drawn with quick stand-ins while background jobs read or
  make the real data (`[nvn] tex_async = standin`; the render thread opens no cache file), the stand-ins are cheaper and smaller
  (`standin_copy`, `standin_rows`), uploads go through a persistent staging ring (`staging_ring_mb`), and an area's first uploads
  are spread over frames (`pool_upload_ms`, 24 ms a frame while a backlog streams in). On Stephen Jayakar's PC the load-in frame after a menu
  went from 3.8 s to about 0.3 s.
- Fewer first-use stalls from shaders: the whole shader pack is kept in memory so no shader file is read during play
  (`[nvn] shader_pack_all`, `shader_pack_resident`), compute pipelines are built ahead on background threads
  (`compute_async = prebuild`), draws no longer wait for a pipeline still being built (`prewarm_wait = false`), two extra threads
  take urgent jobs (`gpl_burst_threads`), and the background build threads scale with the CPU. On Stephen Jayakar's PC, with empty shader
  caches, the worst battle frame went from 142 to 44 ms.
- Faster translated game code (takes effect at the next Set up): the condition flags kept in a local of each function and
  tested from the compared values, native versions of the game's memcpy / memset / strlen and similar routines, the hottest
  functions packed together and small hot functions copied into their callers, the game's zstd decoder run natively (zstd 1.5.7,
  BSD licence), the translated code told that the guest context does not escape (so the compiler keeps its values in
  registers), whole-register vector writes, and temporary guest registers in locals. On Stephen Jayakar's PC the game's main thread used
  about 25% less CPU time and arrival frames after fast travel dropped from 485 to about 320 ms. Stephen Jayakar's profile-guided build
  options (`fefw_build.py --pgo-gen` / `--pgo-use`) are there for developers; releases do not use them.
- Long submissions handed to the GPU in parts at render pass boundaries, so the GPU starts on a frame while the render thread
  still records the rest (`[nvn] split_submit_ms`, off by default), with the GPU's busy time per frame in `[prof] gpu_stats`.

</details>

## Tessera (our 3D renderer)

- The tiled material shader adapts [FAST32_hash_2D](https://github.com/BrianSharpe/GPU-Noise-Lib/blob/e67f60e82291b604d61eba599e4b38053e98bfef/gpu_noise_lib.glsl)
  from Brian Sharpe's GPU-Noise-Lib to place repeated ground textures. The order of rounding matters here.
- The medium disk in Keijiro Takahashi's [KinoBokeh](https://github.com/keijiro/KinoBokeh/blob/34d807576baeb6ba64a6637f447e29a9a3860c4e/Assets/Kino/Bokeh/Shader/DiskKernel.cginc)
  gives the focus blur its pattern. We compute the seven and fourteen points on the two rings. See the
  [notices](../runtime/THIRD_PARTY_NOTICES.md) for both projects.
- Inigo Quilez's [Noise – gradient – 2D](https://www.shadertoy.com/view/XdXGW8) inspired the water's moving light.
  We now generate the gradients and moon grain with our own integer arithmetic.
- Daniel Rákos, *Efficient Gaussian blur with linear sampling* (2010). The sky and bloom blurs pair neighbouring
  binomial weights so that five reads cover nine texels.
- J. Chen, S. Paris and F. Durand, *Real-time edge-aware image processing with the bilateral grid* (2007).
  Local contrast uses a bilateral grid to average nearby pixels of similar brightness across the image.
- Jorge Jimenez, *Next Generation Post Processing in Call of Duty: Advanced Warfare* (SIGGRAPH 2014).
  Interleaved gradient noise varies the shadow samples and motion blur from pixel to pixel.
- Hajime Uchimura, *HDR theory and practice* (CEDEC 2017). A power curve in the shadows blends into a straight
  middle, then an exponential shoulder with the same slope at the join.
- M. Krystek (1985) and B. Kang et al. (2002) for the black-body colour fits. Our white balance uses Krystek's
  CIE 1960 uv rational functions for tint and Kang's xy polynomials above 4000 K, then the Bradford transform.
- Brian Karis, *Real Shading in Unreal Engine 4* (2013), and Eric Heitz, *Understanding the Masking-Shadowing
  Function in Microfacet-Based BRDFs* (2014). We integrate the GGX distribution with Smith masking and Schlick
  Fresnel to make our own reflection table. Sébastien Lagarde and Charles de Rousiers, *Moving Frostbite to
  Physically Based Rendering* (2014), for the rough surface reflection direction.
- Karis (2013) also for the rays of our light cubes, and Mark Colbert and Jaroslav Křivánek, *GPU-Based Importance
  Sampling* (GPU Gems 3, 2007), for the level of the cube that each ray reads.
- Emmanuel Turquin, *Practical multiple scattering compensation for microfacet models* (2019).
  The reflection shader compensates for light lost when the model accounts for only one bounce.
- Yusuke Tokuyoshi and Anton S. Kaplanyan, *Improved Geometric Specular Antialiasing* (2019).
  The character shader adds normal variance capped at 0.18 to the fourth power of perceptual roughness.
- Bryce Bayer's ordered dither for fades, John Halton's sequence in bases 2 and 3 for camera jitter,
  ITU-R BT.709 and BT.2020 primaries and SMPTE ST 2084 for HDR output.

## Techniques from other ports and mods

The idea and its findings; our own code, written here.

- The continued [fefw-recomp](https://github.com/metrist38/fefw-recomp) (metrist38) and its contributor **moistman7**: the Intel
  test matrix that found the two settings losing the GPU (`[gfx] intel_compat`), spin waits on CPUs with 8 or more cores
  (`[kernel] wait_spin`), the lifted code at `/O2`, DLSS retried after a failed frame, wide one-edge pictures kept at 16:9 on
  ultrawide, cheaper held-result checks after a program bind (`[nvn] out_prog_dirty`, `out_memo_held`), the smooth sampler that
  fixes blocky clouds (`[nvn] reserved_sampler`), compile pacing (`[nvn] compile_pace_ms`), the cached camera block
  (`[nvn] camera_patch_cached`) and full-screen pictures keeping their shape on ultrawide (`[fefw] ultrawide_images`), several of
  them through **[EmblemWeave](https://github.com/XiONDiGiTaL/EmblemWeave)** (XiØN), which also showed prompt fonts read through the
  RomFS.
- **Savage Wind Recomp** (Revivedx): scripted performance routes, DLSS model E on RTX 20 / 30 cards, a compiler barrier on polling
  loops and inline multiply-adds for the compatible build.
- **ProjectReLink**: Vulkan objects destroyed on a low-priority thread (`[nvn] reaper`). **TotK Recomp**: the profile stamp that
  warns when a runtime profile is out of date.
- **Eglantine** by Duck912: tagging the game's own images for DLSS, the idea behind DLSS direct output.
- **y9999** (#281) and **moistman7** (fefw-recomp): the extended HDR tone curve (`[hdr] gt_tonemap`).
- metrist38's **fefw-recomp**: the Steam Deck, integrated-GPU and Proton fixes and two texture fixes of 0.3.5 (#307); the launcher's
  mod manager, installer and mod browser (their #272, #273, #275, #286, #287, #289, #291); the RomFS check, the texture leak fix,
  Windows N support, the out-of-memory report, small fixes and native culling on by default (0.3.4).
- **EmblemWeave** by XiØN: mod API version 6's `get_interface`; mod API version 7's on-screen notices and the shared `nxp.host`, `nxp.notice`, `nxp.input`, `nxp.capture`, `nxp.render` and `nxp.graphics` interfaces (EmblemWeave 2edf96c, GPL-3.0-or-later); and EmblemWeave PR #146 by moistman7: the build's transcoder check.
- **Longshot** by MagicBeanDev (GPL-3.0-or-later): the experimental DLSS 5 option (`[dlss] dlss5`), ported from its `gpu/vk/vk_dlss.cpp`,
  settings and shaders. Longshot credits in turn, and so do we: HypeZ85 (Hookshot pull request 1590: the feature's number and parameter
  names), the **OptiScaler DLSS-NR fork** by Dagherbou (GPL-3.0) and the Bloodborne PC port (PMWork) for putting the model's picture onto
  the game's, **RenoDX**'s DLSS 5 addon by clshortfuse (MIT) for the colour blend, and Björn Ottosson for the OkLab constants. **OptiScaler**
  also showed that the driver's NGX library can be called directly.
- **Eden** (GPL-3.0): how unmapped memory, RomFS clashes and code patches are handled.
- **Eden** and **Eglantine** (GPL-3.0-or-later): how mods are loaded, read and matched for the emulator mod parity work (code
  patch rules, RomFS patches, add-on mods, the module layout and the SD card); behaviour only, no code taken.
- **sigmabeta** (Eder Bastos, their #384, brought in as #409): the FSR 4 device features on RDNA 4 and the residency feedback barrier.
- **sigmabeta** (their #385, the native Linux port, landing in parts): the Windows/Linux file layer that save data and game files go through.
- **Ryujinx** TextureScaling: the idea behind host-side dynamic resolution (`[nvn] dynres_host`).
- **TCMalloc**: the design idea behind the small-allocation slots (no code).
- **xc2-recomp** (PR 215): lifting only the functions a mod changes into a DLL that is swapped in at game start; **N64: Recompiled**
  (N64ModernRuntime): jumping over a compiled function's start; **MinHook**: jump blocks near the code. The ideas behind mod swap
  (`"mod_swap"` in `build_options.json`), no code.
- The **Super Ultrawide 32:9** mod for this game (no licence stated, so ideas only): moving the HUD's panes where their global matrix is
  built (`[fefw] ultrawide_hud`), and a checklist of ultrawide places to look at. No code or tables taken.
- The Intel players on issue #81, whose logs and test runs made the Intel fixes possible.
- **Mi-Kel** ([EmblemWeave #71](https://github.com/XiONDiGiTaL/EmblemWeave/pull/71)): the code mods' panels (the Mods window on
  F8 and the menu's Mods tab, `add_panel`, `panel_visible`, the `NxModUi` widgets). Ported from that pull request (GPL-3.0, as here)
  with the same interface, so a mod's panel works in both runtimes.

## This fork
- **[xinthefreefallxai](https://github.com/xinthefreefallxai)**: maintainer. Chose what to build, directed the work, tested every
  change on real hardware and made the releases.
- **Claude** (Anthropic's AI model): wrote the maintainer's code changes under that direction.
- **ranbinrang-rgb**: code mods as DLLs (their pull request #141 to the original, brought in here), and mods that bring their own hook sites (`exefs/*.sites`, lifted by Set up), with the checks around them: a
  mod's sites are kept while it is switched off, hooks are checked against the lifted list, the Mods menu names mods that need
  Set up, and Set up warns about midhook sites where the condition flags are still live; and the same checks for a launcher run
  from a source checkout (Set up notices a mod's new sites and lifts them).
- **Mi-Kel**: the mod installer keeps every file and folder a mod brings, with checks for clashing names (#301).
- **metrist38**: shared-memory clock fixes brought in from the continued fefw-recomp with their commits.
- The [Fortune's Weave decompilation project](https://code.vexcited.com/decompile/fefw): its function and class names helped find the
  game's menu code. No code from it is used.

## What the original was built on, and what both use
- [nxrecomp](https://github.com/drakolordx7/nxrecomp) by drakolordx7: the recompiler this is built on.
- [pokopia-recomp](https://github.com/drakolordx7/pokopia-recomp) (drakolordx7) and [featureJosh/pokopia-recomp](https://github.com/featureJosh/pokopia-recomp)
  (featureJosh): the runtime, tools and launcher this project started from (GPL-3.0).
- [drakolordx7/switch2-recomp](https://github.com/drakolordx7/switch2-recomp): the launcher design this launcher follows.
- [nxnative-penis6](https://git.eden-emu.dev/penis6/nxnative-penis6) by seedds (MIT): the movie decoder front end, its dav1d copy and
  several hardware facts (notices in `runtime/THIRD_PARTY_NOTICES.md`).
- [Kompas9's Switch-Game-Patches](https://github.com/Kompas9/Switch-Game-Patches) (MIT): the Fortune's Weave ultrawide patch, whose sites and
  findings `[fefw] ultrawide` re-implements as runtime hooks.
- [Fortune's Eden](https://github.com/TheSneakyBadger/FEFW-Stable-with-60-FPS-Patch) by TheSneakyBadger (GPL-3.0-or-later), whose map
  started from Jbuck7's 60 FPS cheat: the per-frame sites and scaling rule `[fefw] frame_fixes` re-implements as runtime hooks, and the
  graphics settings files and keys behind `[fefw] reflections`, `ambient_occlusion`, `crowd_detail` and `scenery_detail`.
- [Ryujinx / Ryubing](https://git.ryujinx.app/ryubing/ryujinx) (MIT): the shader translator and tiling code; [Mesa](https://gitlab.freedesktop.org/mesa/mesa) NAK (MIT).
- SuperMarioWonderRecomp (MIT); smo-recomp, ScarletNX and ssbu-recomp (GPL-3.0); [yuzu and Eden](https://git.eden-emu.dev/eden-emu/eden)
  (GPL); libnx (ISC); LLVM libc++abi (Apache-2.0 with LLVM exceptions).
- [Hookshot](https://github.com/NotRexed/Hookshot) (GPL-3.0) and SkyboundTotk: the RomFS mod folder layout and rules followed here, so
  mods work the same in both.
- [nup](https://github.com/a55uka/nup) by a55uka: the `.nup` package format the launcher can read.
- [zbic](https://github.com/kinnay/zbic) by Yannik Marchand (GPLv2; installed by pip at setup, not included here): ZBIC decompression.
- [dav1d](https://code.videolan.org/videolan/dav1d) (BSD-2-Clause), [libvpx](https://chromium.googlesource.com/webm/libvpx) (BSD-3-Clause),
  [Zstandard](https://github.com/facebook/zstd) (BSD), [SDL3](https://github.com/libsdl-org/SDL) (zlib), volk, VulkanMemoryAllocator, Dear ImGui (MIT),
  Vulkan-Headers (Apache-2.0 or MIT).
- [astc-encoder](https://github.com/ARM-software/astc-encoder) (Apache-2.0), [bc7enc_rdo](https://github.com/richgel999/bc7enc_rdo)
  (MIT or public domain), ISPC (BSD-3-Clause).
- AMD FidelityFX / FSR SDK headers (MIT), NVIDIA Image Scaling (MIT), NVIDIA Streamline headers (MIT). No AMD or NVIDIA binaries
  are included; FSR and DLSS files are not distributed.
- [Recomp Achievements](https://github.com/elripalda/RecompAchievements) by Ripalda (its own licence, which lets open-source games use it
  under theirs), with [rcheevos](https://github.com/RetroAchievements/rcheevos) and cJSON inside it (MIT): RecompLauncher achievements.
- [RenHDrum](https://github.com/trzz1214/RenHDrum) (MIT or Apache-2.0): the DualSense haptics library (`renhdrum.dll`).
- [Kenney input prompts](https://kenney.nl/assets/input-prompts) (CC0), DejaVu fonts, [Tauri](https://tauri.app), [Lucide](https://lucide.dev) icons (ISC).
- [Trinity](https://github.com/XiONDiGiTaL/Trinity) (XiØN, MIT): the launcher's Trinity page and the bundled Trinity Core, the shared
  plugin layer for EmblemWeave, fefw-recomp and ObeliskChamber (`launcher/src/trinity/`, `plugins/TrinityCore/`).

Licence texts: `runtime/THIRD_PARTY_NOTICES.md`, `recomp/THIRD_PARTY.md`, `tools/*/licenses/`, `tools/textures/THIRD_PARTY.md` and the
licence files inside `runtime/third_party/`. All of these licences are compatible with the GPL-3.0 this project is released under.
