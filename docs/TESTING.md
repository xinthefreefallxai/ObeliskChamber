# Testing: suites, A/B runs and the run record

One command runs a set of named test cases on either PC and writes one report that says pass or fail for each, with the numbers, logs
and screenshots behind every result. The same runner does A/B performance runs with early stopping and runs an overnight queue.

```
pwsh -File tools\test\run_suite.ps1 preflight                 is this PC ready, and is machine.json right
pwsh -File tools\test\run_suite.ps1 run smoke                 a suite (tools\test\suites\smoke.json)
pwsh -File tools\test\run_suite.ps1 run features --case "slot_*"
pwsh -File tools\test\run_suite.ps1 ab --b "NXRT_GFX_ASYNC_COMPUTE=true" --names off,on --runs 5
pwsh -File tools\test\run_suite.ps1 ab --exe-a build:master --exe-b build:pr300 --names master,pr300
pwsh -File tools\test\run_suite.ps1 build-cache game-build\fefw\build\release --name pr300
pwsh -File tools\test\run_suite.ps1 queue add run nightly     then, before leaving: queue run
pwsh -File tools\test\run_suite.ps1 list -v                   the suites and their cases
pwsh -File tools\test\run_suite.ps1 lint my_route.tt          does a route's timing hold on a slow (cold) boot
```

`run_suite.ps1` only finds Python (`tools\.venv` first) and runs `python -I tools\test\testrun.py` with the same arguments. Exit code: 0
everything passed (a flaky case counts as passed and is marked), 1 something failed, 2 the run could not start.

## Setting up a PC (once)

1. **Test saves.** `work\tests\saves\test_build\` is a whole save folder (`account\<title id>.meta` and the slot folders), used as
   `[fs] save_dir` by every run. Never the real saves: each run gets its own copy. The laptop's set (Dec 4, 2026) is the laptop's slots
   000-003 as they were, and its slot 009 (the save of the async compute A/B) as 004; its `README.txt` lists what each slot holds. The
   desktop has no set yet: copy the laptop's folder over. Game data, so it stays in `work\` (git-ignored) and never in the repository.
2. **machine.json.** Copy `tools\test\machine.example.json` to `work\tests\machine.json` and set the paths: the exe, the base ini (each run
   starts from a copy of it), the run folder, the saves. `budgets` holds this PC's own limits (frame rates differ between the PCs).
   `routes` can add folders with more `.tt` routes, such as Kai's `my_route.tt`.
3. `run_suite.ps1 preflight` says whether everything is found and the PC is quiet enough to measure.

## What a run does

Before the first case, one warm-up launch (`--warmup 0` turns it off) continues the save of the first route case that will run
with `smoke_continue.tt` (or the suite's `warmup_route`), after the same preflight check, and is left out of the results (no history,
no references; it gets none of the case's env or ini, so a fault case's crash never reaches it). The first boot after a build, or after Windows dropped the game files
from its cache, reads cold files: on the desktop (Dec 5) such a boot took 10.3 s to its first frame against 5.9 s, and Continue loaded
in two parts with a 6 s loading screen between them, so a route timed from the launch walked on the loading screen. The warm-up takes
that boot. To measure a player's first boot after an update (cold files), run with `--warmup 0` right after copying the build.

For each case: the preflight check (the game is not already running, other processes keep the CPU and GPU under 20%, there is disk
space, the GPU driver is the one the last run of the suite used), then a sandbox in the case's folder: a copy of the base ini with the
case's ini edits, and a copy of the test saves with `[fs] save_dir` pointing at it. The PC's real ini and saves are never touched, and no
run leaves a setting behind for the next (`[fefw] save_slot` is set per case, never left on 004).

**Tests never load mods** (Kai, Dec 5): the test saves need none, and a mod changes what is measured. Every launch (and every
`tools/perf/ab_run.ps1` run) points `[fs] mods` at an empty folder of its own, so the run folder's `mods\` (RomFS, exefs and DLL code
mods) is never read; the environment wins over the base ini. A case or A/B side that sets `NXRT_FS_MODS` or `fs.mods` (any letter
case) is refused; in a suite that case is reported as refused and the other cases still run. Mod-loader DLLs placed next to an exe
(such as `dinput8.dll`) are loaded by Windows whatever `[fs] mods` says, so test exes come from a clean build folder. A
game folder whose `ObeliskChamber.exe` was built by Set up with exefs mods installed has them compiled in: don't test that exe (test
builds come from the developer build, which applies none).

The game is started with the case's environment (`NXRT_<SECTION>_<KEY>`), its own log, run record, screenshot and script output folders
inside the case folder, the mouse kept off the menus, screenshot thumbnails on and the display kept awake. A run still going at the
case's `timeout_s` is stopped. A crash or freeze report the game wrote next to its exe during the run is copied into the case folder.
Then the case's checks read what the run left behind, the result is compared with the last good run of the same case on this PC
(`work\tests\history.jsonl`: new error lines, first frame, load time, frame rates, the driver), and a case with `reruns` is tried again
when it fails: passing on a rerun is "flaky", not "pass".

Output: `work\tests\runs\<time>_<suite>\` with `report.md` (read this), `summary.json` (for tools) and one folder per case: the log,
`run_events.jsonl`, `frames.csv`, `prof_samples.folded` (when the sampling profiler is on; the runner sets `[prof] sample_out` there over the base ini unless the case sets it), `env.txt` (every variable the run had), the ini copy, the save copy, the screenshots and the script's
`tt\result.json`.

## Suites

| Suite | What it shows | Time |
|---|---|---|
| `smoke` | Every test save starts, Continues, walks and opens the + menu without a crash, freeze, new error line or blank picture; first frame and loads under budget; nothing in the save folder removed | about 10 min |
| `faults` | Failures made on purpose end as meant: five crash kinds (exit 4, a crash report ending with the last events), a freeze (exit 5, a freeze report), Vulkan allocation and pool import failures, render-thread exceptions, the ASTC fallback, a DLSS retry (NVIDIA RTX) | about 15 min |
| `features` | Scripted steps of feature PRs: the slot in use for each save, Continue reads only that slot, the + menu save list, Save to New Slot (#277, #295) | about 10 min |
| `setups` | Player settings other than the defaults (120 and 60 fps, handheld quality, 1080p and 4K output, upscalers, HDR, the game's own single save, mailbox) each draw real pictures | about 20 min |
| `validation` | The Vulkan validation layer over the smoke route (needs the Vulkan SDK); counts what it reports | slow |
| `stability` | 30 minutes of play on two saves with telemetry: no crash or freeze, memory peaks under budget; a cold shader cache start | about 75 min |
| `perf` | Frame rates of the default route against this PC's budgets: a guard, not an A/B | about 5 min |
| `nightly` | smoke, faults, features, setups and stability in one go | about 2.5 h |

**First run on a PC:** the menu presses of the routes are timed on host time from the laptop's route (title at about 10 s, Continue at
about 20 s, the load prompt at about 24 s), and the presses of `menu_saves.tt` and `save_new_slot.tt` are first guesses at the menu's
layout. Read the screenshots of the first `smoke` and `features` run; when a press lands early, move its `@at` later.

## Writing a case

A suite is a JSON file in `tools\test\suites\`: `name`, `description`, optional `include` (other suites' cases first), `defaults` (keys
every case gets, a case's own win) and `cases`. A case:

| Key | Meaning |
|---|---|
| `name`, `about` | the case's name (its folder) and one line on what it shows |
| `route` | a `.tt` script (tools/test/routes, tools/perf/routes, machine.json `routes`); without one the game runs until `timeout_s` |
| `save_slot` | `[fefw] save_slot` for the run |
| `env`, `ini` | environment variables (`NXRT_...`; `{run}` and `{case_dir}` are replaced) and ini edits (`"section.key": value`) |
| `profile` | `[dev] profile`, default `test` (`perf` for timing runs: no stack captures or file events) |
| `cold_cache` | a shader salt new to every run and a pipeline cache file in the case folder: every shader compiled anew, as on a player's first start, and the run folder's caches untouched |
| `saves` | `false`: an empty save folder of the run's own (a first start); never the PC's real one |
| `timeout_s`, `reruns` | the run's time limit (a script gets `[test] wall_timeout_s` 30 s under it, so it ends itself with exit 124); tries after a failure (a pass on a retry is "flaky") |
| `vendor`, `machines`, `disabled` | run only on this GPU vendor or these PCs; skip with a reason |
| `expect` | the checks (below); `"check": null` turns off a default one |

Every case checks by default: a run record was written, no crash, no freeze, no error line that `tools\test\known_errors.txt` doesn't
list; with a route also exit 0 and the script's verdict `pass`, and for a route meant to pass, `route_complete` and `shots_match_ref`
(below). More checks (tools/test/testlib/checks.py):

| Check | Value |
|---|---|
| `exit` | the exit code, or a list: 0 pass, 1 fail, 2 script error, 4 crash, 5 freeze, 6 ended early, 124 wall timeout |
| `end_reason` | the exit summary's reason: `script pass`, `game_exit`, `crash`, `max_seconds`, ... |
| `log_contains`, `log_lacks` | texts that must (not) be in the log |
| `events_min`, `events_max` | `{"kind": n}` counts of run record events |
| `scenes` | scene names the route must have measured |
| `budgets` | `first_frame_s`, `load_s_max`, `scene_min_fps` and `scene_max_worst_ms` (`{"scene": n}`), `hitch_lines_max`, `peak_ws_mb`, `peak_commit_mb`, `validation_errors` |
| `shots_not_blank` | no screenshot is one flat colour or over 5% magenta (missing textures) |
| `crash_report_contains` | texts the crash report must have |
| `save_changes` | the save folder before against after: `added`, `changed`, `removed` (globs that must match), `unchanged` (globs nothing changed may match), `no_removed`, `none` |
| `tt_verdict` | the script's verdict (`pass`, `fail`, `error`, `freeze`, `crash`) |
| `route_waits_for_load` | the route's timing holds on a slow boot (tools/test/testlib/routelint.py): no move (`stick`, or `press`/`hold` of a d-pad direction) before the first wait for the area (`@loaded`, or a wait on the game's state: `@area`, `@world`, `@pos`, `@warp`, `@until`, `@mash`, `@mashuntil`, `@goto`), and no move timed by `@at` or `@frame` after such a wait without an `@origin` between them (both count from the script's start otherwise). A case whose route fails it runs once, without its reruns. On by default with `route_complete`; `testrun.py lint <route>` checks a route by itself, and an A/B report names the problems of its route |
| `route_complete` | the route reached its end: the script wrote `tt\result.json`, passed at its last step or an `@pass`, and every `@shot` file exists. A window closed by hand or a game that quit fails here even with exit 0. On a wall-clock timeout it names the step and says whether frames still came (a route stuck at a step, not a hang; the watchdog ends a hang with exit 5) |
| `shots_match_ref` | the screenshots against this PC's two newest reference runs of the case (`work\tests\refs\<suite>\<case>\<time>\`), with tools/perf/shot_diff.py: a shot differs when it is further from them than twice their own run-to-run noise and over 1.0 of 255; a missing shot or another size fails too. Differences go to the case folder's `ref_diffs\` (side by side) and `ref_diff.txt`. No reference yet: passes and says so; one only: fails (the noise needs two) |

**Reference screenshots.** `run <suite> --save-refs` keeps the thumbnails of each passing route case as a new reference run in
`work\tests\refs\` (game pictures: on the PC only, never in the repository); a run with `--save-refs` isn't judged against the old
references. Save two runs of master before relying on the check, and
save new ones after a change meant to look different merges. Nothing deletes old reference runs; the check uses the newest two.

## A/B runs

`testrun.py ab` runs each side once as a warm-up (left out: a build or a switch of its own starts with cold caches of its own), then
A and B alternating in pairs (A B, B A, ...) so drift falls on both sides, up to `--runs` a side, on `perf_walk.tt` (scenes `still`,
`walk`, `camera`) or `--route`. A run that did not pass is left out and named. The table compares the sides per scene (mean fps, 1% low,
worst frame, render thread replay, frames over 50 ms) and per run (all loads, first frame, hitches, peak working set): a metric whose
ranges are apart is a difference, overlapping ranges are noise. A run counts only when its route reached its end (`route_complete`):
exit 0 alone also comes from a window closed by hand, and such a run is left out with the reason.

Each row also has statistics, for reading: a two-sided Mann-Whitney `p` (exact over every split of the runs up to 8 + 8 runs, sampled with a fixed seed
above; with 3 + 3 it can't go below 0.10, with 5 + 5 not below 0.008), a seeded 95% bootstrap interval of the median difference, the spread (pooled standard deviation in
percent of A's mean) and the runs a side it would take to see a 1% change at that spread (two-sided 0.05, power 0.8; normal
approximation). The report's "Statistics" line says how many mean fps and 1% low rows have p under 0.05 against how many would by chance,
and whether the batch had enough runs to see 1%. They don't change the verdict below, which stays the merge rule's.

The verdict follows the merge rule (CLAUDE.md section 1) for one batch, judged on its numbers only (each scene's mean fps and 1% low,
the run's load time and hitches; the rest is for reading). With that many comparisons one lands apart by chance now and then, so one
scene alone is not called worse: `worse` (two or more scenes, the only scene, or loads or hitches worse with ranges apart), `check` (one
scene of several worse: run again), `gain`, `leans` (needs a second batch or the other PC leaning the same way, and a benefit besides
fps), `noise`, or `not exact` when the screenshots (tools/perf/shot_diff.py) differ beyond run-to-run noise. From the third pair on it
stops early on `worse` (it cannot merge; more runs only cost time), and with `--stop-on-gain` on `gain`.

Two builds: `build-cache <release folder> --name <name>` copies the folder's exe and DLLs to `work\builds\<name>\` (never rebuilding
the run folder), and `--exe-a build:<name>` / `--exe-b build:<name>` run them.

**Build every test build with PGO and ThinLTO** (Kai, Dec 5), for both sides of a two-build A/B and for any build a suite or an
overnight job runs. A plain build is not what the release runs: the release runtime has its profile and ThinLTO (the profile alone takes
about 10% off the render thread, docs/PERF_STATE.md), so a plain build can show a gain or a loss the release won't have. The lifted game
code gets its profile and ThinLTO too. Players' game code has neither (Set up builds it with Zig), so a change that only shows with the
game profile is worth saying so in the report. Build it in a worktree or with `-BuildDir`, never in the run folder or over the folder
`machine.json` runs as its default exe. In one **command prompt** (cmd: in PowerShell `set` makes no environment variable, and the build
comes out plain without a warning), from docs/PGO.md:

```
set NX_RT_FLAGS=-fprofile-instr-use=C:\pgo\rt.profdata
set NX_EXTRA_FLAGS=-fprofile-instr-use=C:\pgo\fefw.profdata -flto=thin
set NX_LTO_JOBS=8
recomp\scripts\build_game.cmd fefw
pwsh -File game-build\scripts\build_fefw.ps1 -BuildDir <its own folder>
```

- The test exe links the runtime statically, so `NX_RT_FLAGS` must be set for this `build_fefw.ps1` run; the release DLL (`-Target
  fefw_rt`) is a different build and isn't used by it. Check the configure output for `fefw: runtime profile ... (id ...)` and
  `fefw: ThinLTO link`.
- ThinLTO goes on the game code only, not in `NX_RT_FLAGS`: with `-flto=thin` in both, the static link fails (`lld-link: linking
  module flags 'ProfileSummary': IDs have conflicting values`), because the runtime and game bitcode carry different profiles (desktop,
  Dec 6). The runtime still gets its profile; only the release DLL is built with the runtime's own ThinLTO.
- No `-march=native` (`/clang:-march=native`) or other instruction-set flag beyond the `-mfma` the build already adds, and never an
  instrumented build (`-fprofile-instr-generate`) for timing.
- Both sides use the same profile files: name them, and each side's commit, in the report. A side whose runtime changed since the
  profile loses profile data in the changed functions; a lifter or `main.sites` change changes most lifted functions and so loses most of
  the game profile: say so when it applies.
- A new `fefw.profdata` written over the old file doesn't recompile the game code by itself (only the runtime hashes its profile): give
  a new profile a new file name.
- `build-cache` copies the exe and DLLs only; copy `ObeliskChamber.sites` and `fonts\` from the build folder too.
- Afterwards set `NX_RT_FLAGS=` and `NX_EXTRA_FLAGS=` again: they apply to every later build in that prompt.

## The run record (what the game writes for tests)

`[diag] run_events = <path>` makes the game write one JSON line per event, read by the runner and by any script
(runtime/include/nxrt/runlog.h has the format). `[dev] profile = test` (or `perf`) turns on a set of these at once; the runner sets it.

| Event | What |
|---|---|
| `manifest` | the build, exe, command line, local and UTC time, Windows, CPU, power plan, RAM, ini, log, and every setting given with its source (env, ini, profile) |
| `gpu`, `tel_gpu` | the Vulkan device, driver, video memory; whether NVML is there |
| `first_frame`, `load`, `loading_on`/`loading_off` | start-up time, each load (seconds, parts, page faults), loading screens |
| `hitch`, `fps`, `scene_begin`/`scene_end` | slow frames, the 10 s summaries, the route's scenes (fps, 1% low, worst, frames over 25/50 ms, render thread ms) |
| `shot` | each screenshot |
| `log_error`, `log_warn`, `logline` | error and warning lines; info lines of the `[diag] log_events` tags (saves, menus, movies, the script) |
| `tel` | every `[diag] telemetry_s`: CPU use of the game and of the rest of the PC, CPU clock, free RAM, working set; GPU clock, temperature, power, use, video memory, throttle reasons (NVIDIA) |
| `hitch_stacks` | `[diag] hitch_stacks_ms`: every thread's stack while a slow frame is still in progress |
| `wait`, `wait_dropped` | `[kernel] wait_events_us` with `[kernel] occupancy`: the main thread's long waits and the job that woke it (queue time against run time) |
| `file`, `read` | `[diag] file_events`: every file opened and every RomFS read with its time |
| `watch` | `[diag] watch`: changes of guest values named by address (map, chapter, menu state, once their addresses are known) |
| `freeze` | a watchdog fire |
| `end` | the exit summary however the run ends: reason, exit code, frames, loads, hitches, errors, peaks of working set and commit, page faults and every gauge |

`[diag] event_ring = N` keeps the last N events in memory too, so the crash, freeze and GPU-fault reports end with them. `[diag]
frame_csv` writes one row per frame. Scripts can wait on the record: `@until events:load >= 2`, `@until watch:chapter == 3`,
`@assert events:log_error == 0`.

## Overnight

`queue add <testrun.py arguments>` writes a job into `work\tests\queue\`; `queue run` runs the jobs oldest first and moves each into
`done\` or `failed\` with its result. A file named `STOP` in the queue folder stops the queue after the job in progress. The runner keeps
the display and the PC awake while it runs.

## Test aids in the game

`[test] crash_kind` and `crash_after_s` (five crash kinds), `[test] freeze_after_s` (the frame thread stops), `[diag]
fail_small_vk_allocation`, `[diag] fail_small_pool_import`, `[nvn] test_throw_every`, `[nvn] astc_gpu_fail_test`, `[dlss]
test_fail_after_s`: runtime/docs/CONFIG_DEV.md, "Test aids" and "Test tooling keys".
