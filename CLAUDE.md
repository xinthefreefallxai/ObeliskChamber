# CLAUDE.md: briefing for Claude Code sessions on ObeliskChamber

Read this before proposing or changing anything. It says what the project is, the rules, how to measure and where things are. Performance numbers, what was tried and what to explore are in `docs/PERF_STATE.md`: read it before any performance idea or work.

**ObeliskChamber** is a PC port, by static recompilation, of Fire Emblem: Fortune's Weave. ARM64 game code is lifted to C++ (`recomp/`), linked against a Windows runtime (`runtime/`) that emulates the console's OS services and translates NVN graphics to Vulkan. Players build the game code locally from their own copy of the game.

**How to work here:**
- Check every speed idea against "Tried" in `docs/PERF_STATE.md` first. Propose a tried idea again only with a reason the earlier measurement doesn't cover.
- Every new behaviour goes behind a switch, off by default, with an A/B ("How to measure"). It merges by the merge rule in section 1; otherwise it doesn't merge, and its switch is removed later.
- Start from "Explore first" in `docs/PERF_STATE.md` when looking for new work.

## 1. Rules (non-negotiable)
- **Nothing from the game in the repo:** no game files, dumped shaders, decompiled game code, assets or text. Native code we write ourselves is fine. Game addresses already in `recomp/games/fefw` (hot.txt, inline.txt) are the existing exception; don't add game data beyond that kind.
- **Credit** any technique taken from another project in the commit, the PR and the code comment. Read others' code only where its license allows; from closed-source projects take ideas only, never code, and never decompile their binaries.
- **Switch + A/B:** off by default and measured. **Merge rule** (Kai, Dec 2026): a change merges when it
  1. is exact (screenshots match within run-to-run noise, or the PR names an intended visual change offered as a player option) and never worse beyond noise in any batch on any tested machine (mean fps, 1% low, GPU ms, hitches, load times), and
  2. either gains clearly on at least one machine (ranges apart), or leans the same way in every batch (on two machines where possible) and has a measured benefit besides fps: fewer copies, barriers or dispatches, less video memory, fewer registers, or a larger gain on weaker hardware.
  Changes that add real complexity or risk without removing work still need a clear gain. Say in the PR which case applies. Remove the switches of ideas that meet neither.
- **No `-march=native` in release builds.** Consider AMD and Intel GPUs: say what a change does on each, or keep it vendor-gated.
- **Git:** never force-push or delete remote branches; never amend pushed commits. No @-mentions in GitHub text. Don't post on issues (draft the text for the owner); PR comments are fine. The owner merges the PRs made for this repo, so every PR must be safe to merge as it stands.
- **Each PR gets a reviewer pass** (a separate read-only agent), and its findings are verified before reporting.
- **Reports:** say when a log wasn't read in full, and give numbers with the runs and ranges behind them.

## 2. Machines and where the time goes
| Machine | Hardware | Role |
|---|---|---|
| Desktop | i7-13700K, RTX 3090 Ti, 4K display | Main target; 4K GPU work |
| Laptop | i7-10870H, RTX 3070 Laptop, 16 GB | Unattended A/B suites, 2560x1440 output |

Measured state (where the time goes) is in `docs/PERF_STATE.md` section 2.

## 3. Tried

The table of tried ideas and their results is in `docs/PERF_STATE.md` section 3. Don't propose one again without a new reason.

## 4. In flight (leave these to their owners)
PR #259 lighting fake loops (laptop at full render size: GPU −2.7% uncapped, −1.6% at a 60 fps cap; screenshots match at the cap), #261 DLSS writes into the output (direct path at true DLAA 1440p, GPU −0.7%, fps within noise; the first fade-in screenshot after a load is brighter, to check at 4K on the desktop). Also planned: hazard tracker on unified layouts, async compute chains, light-loop scalarisation, lighting variants per tile, native PhysX ray cast, csregs, game-code PGO, packed RomFS, an upload command buffer. Pick something else unless asked.

## 5. Explore first

The ranked list of barely touched directions, each with what to measure first, is in `docs/PERF_STATE.md` section 5.

## 6. How to measure
- **Test suites and A/B runner:** `tools/test/run_suite.ps1` (`run <suite>`, `ab`, `queue`); `docs/TESTING.md` says what each suite and case checks, how runs are sandboxed (own ini and save copies, never the real ones), the run record's events and the A/B verdict. Read it before running or changing tests.
- **Test builds get PGO** (runtime and lifted game code) **and ThinLTO** (lifted game code only: in both, the static link fails), never `-march=native` or an instrumented build, both sides from the same profiles: commands and pitfalls in `docs/TESTING.md` ("Build every test build with PGO and ThinLTO").
- **A/B tool:** `tools/perf/ab_run.ps1` (`-A`/`-B` environment strings, `-Runs`, `-Warmup`, a route `.tt`), then `tools/perf/perf_report.py` for per-scene mean fps, 1% low, worst frame, hitches and render-thread replay. Routes and scene meanings are in `docs/PERF_ROUTES.md`.
- **GPU-bound A/B:** uncap with `NXRT_FEFW_FPS120=1;NXRT_FEFW_FPS240=1`. Use `NXRT_PROF_GPU_STATS=300` for GPU busy time, pass ends and barriers.
- **Log lines that matter:** the 10 s hitch summary and per-hitch lines, `load: load N` lines (time and page faults per load). Off by default, turn on when needed: `nvn.census` (memory, `[diag] load_census = 1`; it runs 1,200 presents after each load ends (about 10–20 s at 120–60 fps) and causes a stutter there, so leave it off in timing runs), `nvn.rstats` (render thread, `[nvn] replay_stats = N`) and the main-thread wait split (`[kernel] occupancy = N`).
- **Settings:** every key has a row in `runtime/docs/CONFIG.md` (player and tuning keys, by topic, with a Kind column) or `runtime/docs/CONFIG_DEV.md` (logging, profiling, measurement, test). The build warns about a key the code reads with no row. A new key needs a row in the right topic; a key players may change also goes in `docs/SETTINGS_GUIDE.md`.
- **Noise:** the laptop's run-to-run spread is about ±2% on mean fps and more on 1% lows. Use 4–5 runs a side, and treat overlapping ranges as no clear gain. A merge on consistent direction (merge rule, section 1) needs at least two batches or two machines, each batch's direction reported; one batch is not enough.

## 7. Where things are
| Area | Files |
|---|---|
| Lifter (ARM64 → C++) | `recomp/nxrecomp/` (`lift/a64.py`, `lift/tier2`, `opt.py`, `funcs.py`, `jumptables.py`); helper headers `recomp/include/nxrecomp/` (`ctx.h`, `cxx*.h`, `neon.h`, `fpexact.h`); per-game `recomp/games/fefw/` (hot.txt, inline.txt, config.py) |
| Game build | `game-build/fefw/src/` (`fefw_main.cpp`, `fefw_hle.cpp`), `game-build/release/fefw_build.py`; `docs/BUILDING.md`, `docs/PGO.md` |
| Calls, HLE, SDK overrides | `runtime/src/core/dispatch.cpp` (flat function table, thunks), `abi_glue.cpp`; overrides via `hle_register` + `module_override_symbol` (example: `kernel/busy_mutex.cpp`) |
| Threads and scheduling | `runtime/src/kernel/sched.cpp`, `kernel/` |
| Memory | `runtime/src/mem/memory.cpp` (heap section, lazy commit), `mem/write_watch.cpp` (write tracking for pool copies) |
| NVN → Vulkan | `runtime/src/gfx/nvn/`: `nvn_replay.cpp` (draw path, 6.8k lines), `nvn_cmdq.cpp` (record worker), `nvn_gpu.cpp` (barriers, passes), `nvn_gpu_pool.cpp` (imports, mirrors), `nvn_gpu_texture.cpp` (textures, census), `nvn_pipeline.cpp`, `nvn_shaders.cpp`, `api_dlss_replay.cpp` |
| Shaders | Offline translation at Set up: `tools/shaders/` (Ryujinx's C# translator built from staged sources plus patches, `ampere/` front end and decoder, `harness/`, `oracle/`); per-shader edits `tools/shaders/lighting_edit.py`. Loading and SPIR-V patching at run time: `runtime/src/gfx/nvn/nvn_shaders.cpp`, `nvn_spirv_patch.cpp` |
| Files | `runtime/src/services/fs_romfs.cpp` |
| Perf tools | `tools/perf/` (`ab_run.ps1`, `perf_report.py`, `hitch_detail.py`, `shot_diff.py`, `prof_hitch.py`) |
| Code map | `docs/CODEMAP.md`: every source file of ours with its size and the first sentence of its header comment. Start there before searching; regenerate with `python tools/dev/codemap.py` after adding or moving files |
| Claude Code setup | `.claude/agents/` (`pr-reviewer`, `log-digest`, `researcher`, `gpu-researcher`, `cpu-researcher`, `codegen-researcher`, `recomp-scout`, `code-explorer`, `claims-check`), `.claude/settings.json` hooks (`.claude/hooks/guard.py`, `session_start.py`) |

## 8. Working with Claude Code
- **Agents:** the per-PR reviewer pass uses `pr-reviewer` (two or three independent ones for hardware we can't test). Hand any log, run record or report longer than a few hundred lines to `log-digest`. Research rounds use `researcher`, or `gpu-researcher` / `cpu-researcher` / `codegen-researcher` for GPU, runtime CPU or lifter questions, given the area thread's notes; `recomp-scout` checks related projects for news since a date; `code-explorer` locates our code from `docs/CODEMAP.md`; `claims-check` is a separate accuracy pass on an A/B report or research write-up before it goes to Kai (the pass that wrote a text doesn't approve it). Not general-purpose agents.
- **Guard hook:** `.claude/hooks/guard.py` blocks force-push, pushes to master, remote branch deletes, amending pushed commits, `git add --force`, commits with staged game data, and `-march=native` added to release build files. If it blocks something legitimate, ask Kai; don't work around it.
- **Change only what was asked.** No opportunistic improvements, renames or reformatting outside the change.
- **Keep output small:** filter builds, logs and diffs (`tail`, `grep`, `Select-String`), and turn on only the log categories a question needs for a run.
- **Don't build on:** `tools/perf/routes/fefw_map.tt` for walking tests (it has no walking; use Kai's `my_route.tt` or `tools/test/routes/perf_walk.tt`); switches of ideas that weren't merged (git history only); `tools/perf/ab_run.ps1` for new work once `run_suite.ps1 ab` has been checked against it on a PC.
- **Long sessions:** before starting fresh, write a short note: what changed, what is still broken, the next test to run.

# Compact instructions
When compacting, keep the task, the branch and PR numbers, A/B numbers with their runs and ranges, files changed, and open questions. Drop file listings and log output.
