# Everything Obelisk Chamber changes, in detail

Obelisk Chamber is made by static recompilation: the game's code is translated to C++ and compiled into a regular Windows program,
which runs on a small runtime that stands in for the console's system software and draws with Vulkan. It is not an emulator.

The [README](../README.md) has the short version; this page lists what Obelisk Chamber adds to Goldoire's fefw-recomp, with the setting behind each. Release by release: [releases](releases).

## Highlights, with their settings

The program, settings and package files carry the new name (`ObeliskChamber.exe`, `ObeliskChamber.ini`,
`ObeliskChamber-launcher.exe`); the runtime DLL is still `fefw_rt.dll` and the game's options still sit under `[fefw]`, so existing
mods and settings keep working. A settings file from before the rename (`fefw.ini`) is copied to the new name the first time the game
or the launcher starts.

Everything the original already does (60 / 120 fps, DLSS, FSR 3 and XeSS, frame generation, ultrawide, Linux and Steam Deck) is
still here: see [what Goldoire's fefw-recomp gives players](CREDITS.md#the-original-fefw-recomp-by-goldoire). On top of that:

### Inside the game's own menus
- **Recomp Options** under **+ > System**: Display, Graphics, Frame Rate and Audio tabs built from the game's own Settings widgets.
  Most settings apply to the running game.
- **Save slots** keep the last 50 autosaves by default. Manual saves have their own numbered files. Open **+ > Save** to see
  each file's portrait, chapter, location and play time in the game's save box. Press **Y** to add a note.
- **DLC / Mods** on the title screen: every mod listed on a RomFS tab and an ExeFS tab, switched on or off there.
- **Quit Game** under **+ > System**, in the game's own yes / no dialog.

### Plays at its real speed
- **Frame-rate fixes** (`[fefw] frame_fixes`): at 60 and 120 fps, capes, hair, physics, camera shake, animation eases, map markers,
  menu timers and dialogue typing keep their real speed instead of running 2x or 4x fast.
- **Battle-map units walk at the right speed** even when the frame rate falls below its target (`[fefw] real_step`).
- **Faster loading and fewer hitches**: textures stream in behind quick stand-ins, shaders are kept in memory and built ahead,
  and the render thread's Vulkan calls run on a worker (much of it from Stephen Jayakar's fork, see [CREDITS.md](CREDITS.md)).

### Picture
- **[3D Renderer](SETTINGS_GUIDE.md#3d-renderer-and-glow)** defaults to **Game**. **Tessera** is our experimental 3D renderer for updates 131072 and 1.2.0.
  Choose it under **Picture** in the launcher or **Graphics** in the game and restart. **F1 > Graphics > Live render state** shows which renderer drew the scene.
  If the picture goes black or play becomes unstable, choose **Game** in the launcher and restart.
- **Graphics presets** (Low / Handheld / Medium / High / Ultra) in the launcher, the F1 menu and Recomp Options, including the game's own
  reflections, ambient occlusion, crowd and scenery detail.
- **The game's own HDR** for both On and Auto, with live calibration and a choice of HDR10 or scRGB. Auto follows the display's HDR setting.
- **More of ultrawide**: talk portraits widened to show much more of their art, full-screen pictures and framed panels that keep their
  shape, and the world map's dots and routes staying on the map.
- **DLSS writes straight into the game's output**, a DLSS model choice that applies live, and dynamic resolution that lowers the
  render size only where it gains frame rate.
- A **screenshot key** (F12; on or off in F1 > Display, another key in `controls.ini`): pictures go to the `screenshots` folder next to the game.
- A **Handheld** quality choice beside Docked, stereo or 5.1 sound, and fixes for **Intel GPUs**, and for **Steam Deck** and
  other integrated GPUs (from metrist38's fefw-recomp; not tested on our side).

### Modding
- Emulator-style **code patches** (`.ips`, IPS32, `.pchtxt`, including code caves) are built into the game at Set up.
- **DLL mods** can add hook sites of their own, give the game functions to call, edit data files as they load, and show list
  screens and panels in the game's style. The mod interface (version 7) is shared with EmblemWeave and Trinity's plugin layer, so a
  mod's panel works in both games' ports. Code mods can also show short on-screen messages, take the controls for their own
  screen, save a screenshot and set the picture controls.
- The launcher's mod installer keeps every file a mod brings, and offers a mod's optional variants.

### Launcher
- Redesigned after the game's own menus, with keyboard and controller navigation as in the game, and an option to draw it with the
  game's menu art read from your dump (nothing is copied).

### Measured and documented
- **Every setting is documented**: a [settings guide](SETTINGS_GUIDE.md) for players and a full
  [reference](../runtime/docs/CONFIG.md) of every key.
- **The release runtime is built with profile-guided optimisation and ThinLTO**, from a profile recorded on real play. Building it
  yourself adds tuning for your own CPU ([docs/PGO.md](PGO.md)).
- Changes are measured before they ship: scripted routes, an A/B runner and reports ([docs/PERF_ROUTES.md](PERF_ROUTES.md)),
  a one-command test runner with named suites and early-stopping A/B runs ([docs/TESTING.md](TESTING.md)), plus a CI build
  and runtime tests on every change.

## The detailed list up to 0.3.4


Release by release: [docs/releases](releases) (0.3.0 onwards; earlier notes are on the [Releases](https://github.com/xinthefreefallxai/ObeliskChamber/releases) page).

**Inside the game's own menus**
- **Recomp Options**: a screen under **+ > System**, built from the game's own Settings widgets, with Display, Graphics, Frame Rate
  and Audio tabs. Most settings apply to the running game (render scale, shadow resolution, quality, frame rate, dynamic resolution
  and more); **-** restores the defaults after a confirmation
- **Quit Game**: the last entry under **+ > System**. It asks in the game's own yes / no dialog, then ends the game the same way as
  the F1 menu's **Quit game**
- **Continue** opens Load with the latest valid autosave selected. Without one, manual saves default to newest first.
- **Extras > Delete Save Data** lists only numbered files and is disabled when there are none. Confirm twice to delete a file.
- **Sort** with **X** (**R** on the default keyboard) to switch between slot number and newest first.
  The button prompt shows the active order on the current tab as **Sorted by Slot** or **Sorted by Date**.
  Save, Load and Delete share one sort order. Autosaves has its own. The game remembers both in the INI across launches.
  New Save File and Latest Autosave stay at the top of their tabs. Sorting leaves the rotation unchanged.
- **Autosaves** initially lists checkpoints newest first. Switch tabs with L / R from **Continue** or **+ > Save**.
  **New Game** joins the same rotation at its first successful checkpoint.
  When backing up or moving saves, keep each slot’s `.state` folder with it if present. It holds changes
  the game saved between checkpoints, including global settings and chapter or route progress.
- **Save and Load** in the + menu show the game's save box for every visible file. Only a confirmed manual save
  can replace a numbered file. Set `[fefw] autosave_count` to keep 1 to 1,000 checkpoints.
- **DLC / Mods** on the title screen: every mod listed on a RomFS tab and an ExeFS tab, switched on or off there

**Picture and performance**
- **Graphics presets** (Low / Handheld / Medium / High / Ultra) in the launcher, the F1 menu and Recomp Options. Low also turns down the game's
  own reflections, ambient occlusion, crowd and scenery detail (`[fefw] reflections`, `ambient_occlusion`, `crowd_detail`,
  `scenery_detail`), which edit the game's graphics settings files as they load
- **Frame-rate fixes** (`[fefw] frame_fixes`): at 60 and 120 fps, capes, hair, physics, cutscene camera shake, animation eases, map
  markers, menu timers and dialogue typing keep their real speed instead of running 2x or 4x fast
- **The game's own HDR picture** with live switching from SDR. Neutral HDR10 output preserves the game's 10-bit PQ frames exactly.
- Settings that the running game can take apply at once from the F1 menu and Recomp Options (presets, render scale, shadows,
  quality, frame rate, dynamic resolution, upscaler)
- **Intel GPUs** (Arc and integrated): the paths that lost the GPU at the title screen are turned off by themselves
  (`[gfx] intel_compat`)
- Faster loading and fewer hitches: textures stream in behind quick stand-ins, shaders are kept in memory and built ahead, the
  render thread's Vulkan calls run on a worker, fewer GPU barriers, faster translated game code (most of it from Stephen Jayakar's
  fork, see [CREDITS.md](CREDITS.md)), and cheaper per-draw checks
- Defaults that follow the hardware: worker threads, spin waits and background shader threads scale with the CPU; DLSS model E on
  RTX 20 / 30 cards; DLSS that recovers after a failure under video memory pressure
- A DLSS model choice that applies live
- Dynamic resolution that lowers the render size only where it gains frame rate
- Coarser shading for chosen draws, and options to skip or spread repeated compute work
- A **Handheld** quality choice (the console's handheld reductions) beside Docked
- Speakers: stereo or 5.1
- Lower runtime overhead in three hot paths, and a corrected input-delay figure in the overlay
- Movies decoded with dav1d's own assembly and a deeper decode buffer, so the 1440p cutscenes stay in step with their sound
- Ultrawide: framed panels, the Stats / roster frame and the World Map picture keep their 16:9 shape while dims and full-screen
  backgrounds still cover the whole screen, and the world / quest map's location dots, routes and route outlines stay on the map.
  Full-screen pictures (title, loading screens, illustrations) keep their shape (`[fefw] ultrawide_images`), and the output lists
  are grouped by shape (16:9, 21:9, 32:9) with a "This monitor" entry
- An F1 menu that no longer dims the game (so picture settings can be judged while changing them) and can be moved with the mouse
  or the right stick

**Mods**
- Code patches (`.ips`, IPS32, `.pchtxt`) from a mod's `exefs` folder are applied when the game is built
- DLL mods can bring hook sites of their own (`exefs/*.sites`, added by Set up; contributed by ranbinrang-rgb), give the game
  functions to call, edit the game's data files as they are loaded, and open a list screen in the game's style (mod interface
  versions 2 to 4)

**Launcher**
- Redesigned after the game's menus: a title-style list, framed panels with tabs, a help box and key help; keyboard and controller
  navigation as in the game
- An option to draw the launcher with the game's own menu art, read from your dump when the launcher starts (nothing is copied)
- New name and icon

**For people who build it themselves**
- Profile-guided optimisation and ThinLTO for the game code, a profile-guided runtime, and per-PC build tuning
  (`build_options.json`); see [docs/PGO.md](PGO.md)
- Mod swap (`"mod_swap": true` in `build_options.json`, off by default): what mods change in the game's code is built into a small DLL
  that is put in place when the game starts, so Set up after a mod change builds that DLL instead of the game
- A release runtime (`fefw_rt.dll`) built with a profile and ThinLTO; the game code itself stays a general build
- Repeatable performance runs: scripted routes, an A/B runner and a report ([docs/PERF_ROUTES.md](PERF_ROUTES.md))
- A CI build of the runtime on every change, and a runtime test suite that passes in full

## About these releases

> [!NOTE]
> This fork was made for personal use, and its releases are play-tests: they have had one person's testing on one PC, and updates
> come when the maintainer wants something for their own play. The redesigned launcher is new and has had little testing.
>
> A release is a general build that runs on any supported processor. If you know how to build from source, that is the better
> option: profile-guided optimisation, ThinLTO and tuning for your own CPU are available there. See
> [docs/BUILDING.md](BUILDING.md) and [docs/PGO.md](PGO.md).

The maintainer's changes in this fork were written with Claude (Anthropic's AI model), directed and tested by the maintainer.
