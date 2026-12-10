# Profile-guided build (PGO)

A profile-guided build compiles the lifted game code twice. The first, instrumented build counts which branches and calls the game takes while you
play. The second build uses those counts to lay out and inline the code for the paths that matter. Only the lifted game code is instrumented (the
CPU-heavy part: the game's main thread and job workers); the runtime is compiled as usual.

This needs the **developer build** (docs/BUILDING.md). The release package builds `ObeliskChamber.exe` with the bundled Zig, which has no profile runtime and
no `llvm-profdata`, so Set up cannot do it (`fefw_build.py --pgo-gen` / `--pgo-use` can, by hand: see the last section).

## What you need

- A working developer build first: the toolchain of docs/BUILDING.md (Visual Studio 2022 Build Tools, LLVM 23 or newer in
  `C:\Program Files\LLVM`, CMake, Ninja, uv, .NET 10), the steps of "By hand, from a clean checkout" done once, and the game running from it.
- LLVM's `llvm-profdata.exe` and its profile runtime (`clang_rt.profile*.lib`). Both come with the LLVM installer. `game-build/fefw/CMakeLists.txt`
  finds the runtime's folder next to the compiler on its own.
- A folder for the profiles **without spaces in its path**, e.g. `C:\pgo`.

Keep everything else the same between the two builds: `recomp/games/fefw/main.sites`, the lifter, and any other flags. A function whose lifted
code changed gets no profile data. The developer build does not apply exefs patches (that is the release package's Set up): put patches you want in
both builds into `main.sites` as `patch` lines.

## 1. Instrumented build

From the repository root, in a normal command prompt:

```
set NX_EXTRA_FLAGS=-fprofile-instr-generate
recomp\scripts\build_game.cmd fefw
pwsh -File game-build\scripts\build_fefw.ps1
```

The changed flags recompile every lifted module (the long step).

## 2. Play to record the profile

Set where the counters go, as a Windows user environment variable (Settings > System > About > Advanced system settings > Environment Variables)
or in the command prompt that starts the game:

```
LLVM_PROFILE_FILE = C:\pgo\fefw-%p.profraw
```

`%p` is the process id, so every session writes its own file. Then play the parts you care about. Battle maps, unit and class menus, the hub,
level-ups and a few area loads give a good mix. Several shorter sessions are as good as one long one. The instrumented game runs slower than
a normal build; that does not spoil the profile.

**End each session by closing the window.** The counters are written when the process ends (the log says
`pgo: profile counters written`). A crash or a killed process writes nothing for that session.

## 3. Merge the profiles

```
"C:\Program Files\LLVM\bin\llvm-profdata.exe" merge -o C:\pgo\fefw.profdata C:\pgo\*.profraw
```

Use the `llvm-profdata` of the same LLVM version that compiled the instrumented build.

## 4. Optimised build

```
set NX_EXTRA_FLAGS=-fprofile-instr-use=C:\pgo\fefw.profdata
recomp\scripts\build_game.cmd fefw
pwsh -File game-build\scripts\build_fefw.ps1
```

Unset `LLVM_PROFILE_FILE` afterwards if you set it for your user (the optimised build writes no profiles; the variable just does nothing).

## Back to a normal build

```
set NX_EXTRA_FLAGS=
recomp\scripts\build_game.cmd fefw
pwsh -File game-build\scripts\build_fefw.ps1
```

`build_game.cmd` passes `NX_EXTRA_FLAGS` on every configure, so an empty value really removes the flags.

## How the counters get written

LLVM's profile runtime writes its counters from an `atexit` handler. This process ends with `TerminateProcess` (closing the window, the self-test,
`[boot] max_seconds`) or `ExitProcess` (the game's own exit), which skip those handlers. The runtime therefore calls `nxrt::profile_flush()`
(`runtime/src/core/pgo.cpp`) just before it ends the process. In a build without the profile runtime that function does nothing:
`__llvm_profile_write_file` resolves to a stub through the linker's `/alternatename`.

## ThinLTO (on top of PGO)

The lifted game is split into about 220 translation units (153 for `main` alone), compiled separately. A call from one unit into another
can never be inlined. With ThinLTO the units are compiled to LLVM bitcode, and `lld-link` optimises across all of them when it links
`ObeliskChamber.exe`: with the profile, it inlines the hot calls that cross units. The same `fefw.profdata` works; nothing has to be played again.

Add `-flto=thin` to the flags of the optimised build:

```
set NX_EXTRA_FLAGS=-fprofile-instr-use=C:\pgo\fefw.profdata /O2 /clang:-march=native -flto=thin
recomp\scripts\build_game.cmd fefw
pwsh -File game-build\scripts\build_fefw.ps1
```

- `build_fefw.ps1` sees `-flto` in `NX_EXTRA_FLAGS` and configures the `ObeliskChamber.exe` link for it (`FEFW_THINLTO`, a cache in
  `game-build\fefw\build\release\lto-cache`). Without `-flto` the link is the usual one.
- The compile step gets faster (it stops before code generation); the link does the code generation of the whole game and takes much
  longer than before, with all cores busy. A re-link after a small change reuses the cache.
- The link needs a lot of memory. If it runs out, limit its parallel jobs: `set NX_LTO_JOBS=8` (or lower) before `build_fefw.ps1`.
- The instrumented build stays without `-flto`; the profile does not depend on it.
- Back to a plain PGO build: drop `-flto=thin` from `NX_EXTRA_FLAGS` and run both steps again.

## The runtime (PGO and this machine's instruction set for the recomp's own code)

`NX_EXTRA_FLAGS` covers the lifted game code only. The runtime (the render thread's NVN replay, the kernel and service code the game
calls) is compiled generically. `NX_RT_FLAGS` gives its compile extra flags; `build_fefw.ps1` passes it on every configure, and a change
recompiles the whole runtime (a few minutes). The lifted libraries are not rebuilt: keep the optimised ones.

```
rem 1. counters in the runtime only
set NX_RT_FLAGS=-fprofile-instr-generate
pwsh -File game-build\scripts\build_fefw.ps1

rem 2. play (the game code is still the optimised one, so it runs near full speed), close with the window's X
set LLVM_PROFILE_FILE=C:\pgo\rt-%p.profraw
ObeliskChamber.exe

rem 3. merge into a profile of its own and build with it
"C:\Program Files\LLVM\bin\llvm-profdata.exe" merge --output=C:\pgo\rt.profdata C:\pgo\rt-*.profraw
set NX_RT_FLAGS=-fprofile-instr-use=C:\pgo\rt.profdata /clang:-march=native
pwsh -File game-build\scripts\build_fefw.ps1
```

- Keep `rt.profdata` apart from `fefw.profdata`: one is for `NX_RT_FLAGS`, the other for `NX_EXTRA_FLAGS`.
- After a runtime source change (a `git pull`), the functions that changed lose their profile data and are built without it; the rest
  keeps it. Profile again after large runtime changes.
- An exe built with `/clang:-march=native` runs only on CPUs with the same instruction sets.
- Back to the generic runtime: `set NX_RT_FLAGS=` and run `build_fefw.ps1`.

## A release runtime (fefw_rt.dll with a profile, and ThinLTO)

A release ships the runtime as `fefw_rt.dll`, built on this machine; players link `ObeliskChamber.exe` against it on their own PC. The DLL can be
built with the runtime's profile and ThinLTO, so every player gets a profile-guided render thread without building anything differently. The
lifted game code on the players' side is unchanged (Set up compiles it with the bundled Zig, without a profile).

1. Record the runtime's profile with the developer build, as in "The runtime" above, but **without** `/clang:-march=native` in either step.
   Play broadly: several chapters, battles, menus, cutscenes, a save and a load. Merge the runs into one `rt.profdata`. A profile from the
   developer build fits the DLL: it is the same runtime source with the same flags (only `fefw_main.cpp` differs, by `FEFW_RT_DLL`).
   Then stamp it, from the same checkout: `python tools\perf\pgo_stamp.py C:\pgo\rt.profdata` writes `rt.profdata.stamp.txt` with
   the git tree of `runtime/` it was trained on. `make-release.ps1` compares it with the source it packs and warns when the runtime has
   changed since (with how much), or when the profile has no stamp.
2. Build the DLL with it, in its own build folder:
   ```
   set NX_RT_FLAGS=-fprofile-instr-use=C:\pgo\rt.profdata -flto=thin
   pwsh -File game-build\scripts\build_fefw.ps1 -Target fefw_rt -BuildDir build\rtdll -CMakeArgs "-DFEFW_RT_DLL=ON -DNXRT_DAV1D_ASM=ON"
   ```
   Leave out `-flto=thin` for a profile alone. With it, the configure says `fefw_rt: ThinLTO link`, and the link takes longer (a cache in
   `build\rtdll\lto-cache` makes the next one quick). `NX_LTO_JOBS` limits its parallel jobs, as for the exe.
3. Pack it as usual: `pwsh game-build\scripts\make-release.ps1 -Version <x.y.z>`.
4. Before publishing, compare it with the previous release on the same route (the release's own Set up, the same settings): average fps,
   1% lows and frames over 20 ms.

- The configure stops if `NX_RT_FLAGS` names an instruction set (`-march=`, `-mcpu=`, `/arch:`, `-mavx`, `-mfma`): the release also runs on
  CPUs without AVX or FMA3 (Set up's compat build), and a DLL built for this machine would crash there.
- `-fprofile-instr-generate` in `NX_RT_FLAGS` builds an instrumented DLL (the configure warns). It is only for recording a profile from a
  release-style game folder, never for a release.
- Afterwards set `NX_RT_FLAGS=` again before other builds: the variable applies to every `build_fefw.ps1` run.
- A runtime change since the profile only costs the changed functions their profile data. Record again when much of the render code changed.
- A new profile written over the old file recompiles the whole runtime: the configure hashes the file (`fefw: runtime profile ... (id ...)`).
  Before that, only changed sources were rebuilt, and ThinLTO stopped at the link with `linking module flags 'ProfileSummary': IDs have
  conflicting values`. A build folder from before this change needs one clean rebuild (delete `build\rtdll`).

## Set up's build with llvm-mingw instead of Zig (developer test)

`fefw_build.py` (Set up's build of the lifted game code) can compile and link with an
[llvm-mingw](https://github.com/mstorsjo/llvm-mingw) toolchain in place of the bundled Zig, to compare the two on the same lifted code.
It's off by default and only for tests; release builds and Set up keep Zig.

- Download an llvm-mingw release zip for Windows on x86_64 with UCRT (`llvm-mingw-<version>-ucrt-x86_64.zip`) and extract it to a
  folder without spaces, e.g. `C:\llvm-mingw`.
- Work in a **copy** of a release game folder, not the one you play: a build with another toolchain has another build stamp, so
  the launcher's check sees it as out of date, and Set up from the launcher would build it again with Zig. Changing the toolchain
  (or going back) also lifts everything again, as a new profile does.
- From that copy's folder, with the same `--exefs` and `--game` paths Set up uses:

```
tools\python\python.exe tools\build\fefw_build.py --exefs <exefs folder> --game <game folder> --toolchain C:\llvm-mingw
```

- `--lto` adds ThinLTO for the lifted code (the bundled Zig 0.17 can't: zig#31958). Its cache is `build\lto-cache`, kept between
  builds. The link's parallel jobs are capped by free memory, as the compiles are (`build_options.json` `job_gib`).
- `--pgo-use <.profdata>` works as with Zig, but the profile must be readable by the toolchain's own `llvm-profdata` (merge it with
  `C:\llvm-mingw\bin\llvm-profdata.exe`). A profile recorded from the developer build only partly fits: its lifted code and file
  paths differ. For a fair test, record one from this build: `--pgo-gen
  C:\llvm-mingw\lib\clang\<version>\lib\windows\libclang_rt.profile-x86_64.a`, play, merge, then `--pgo-use`.
- What changes besides the compiler: `-O1` is built as `-O2`, as Zig does, so the plain comparison is like for like (a
  `build_options.json` `"opt": "O3"` is a real `-O3` here, also at the ThinLTO link, but `-O2` under Zig). The C++ runtime is linked into the exe (`-static`),
  as Zig does. Zig still names the processor for `"cpu": "native"`.
- Use the UCRT build of llvm-mingw: the msvcrt one would give the exe a different C runtime from `fefw_rt.dll`.
- For an A/B, build both sides from the same package and dump and record the toolchain's `clang --version` with the results. The
  two compilers' defaults can differ beyond these flags (tuning, stack protector): compare `zig c++ -###` with
  `x86_64-w64-mingw32-clang++ -###` on one unit before reading a timing difference as the toolchain's.
