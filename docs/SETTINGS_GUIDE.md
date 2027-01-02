# Settings guide

This guide covers the settings a player might want to change, says what each one does, and says **who gains from changing it**.
For most people the defaults are right. The launcher's **Settings**, the **F1** menu and **+ > System > Recomp Options** in the
game cover the common ones, so you rarely need to edit a file by hand.

This is one of three settings documents:

- **This guide:** what a player might change, by topic.
- **[runtime/docs/CONFIG.md](../runtime/docs/CONFIG.md):** the full reference. It lists every setting with its default and what it does,
  one file per topic (mods, frame rate, shaders, textures, GPU memory, CPU and threads...), with CONFIG.md as the index.
- **[runtime/docs/CONFIG_DEV.md](../runtime/docs/CONFIG_DEV.md):** keys for logging, profiling, measuring and testing. You only need them
  when a developer asks for a log with one of them.

## Where settings live

- **`ObeliskChamber.ini`** (in the game folder) holds most keys, under sections such as `[fefw]`, `[gfx]` and `[nvn]`.
- **`controls.ini`** (in the run folder) holds the keys the menus write for picture and input: `[hdr]`, `[upscale]`, `[latency]`,
  `[picture]`, `[display]`, `[fps]`, `[pad]` and the key bindings. Explicit HDR, upscaling, latency and picture settings in
  `ObeliskChamber.ini` take priority at startup. Setting a `[picture]` preset or even one colour adjustment there replaces
  the whole set of colour adjustments. Dithering and the colour-blind filter have separate overrides.
- **Environment variables** win over both: `NXRT_` + section + `_` + key in capitals, for example `NXRT_NVN_REPLAY_THREADS=1`.
- A key you set by hand always wins over an `auto` default. If you copied lines from a guide or an old test build, remove them when
  you no longer need them, or they keep overriding newer defaults.

Most `auto` defaults look at your hardware and write what they chose to `ObeliskChamber.log`, so the log tells you what you got.

## Quick picks: who should change what

| If you have... | Try | Why |
|---|---|---|
| **A slower GPU** (GTX 10 / 16 series, RX 500 / 5000, an integrated GPU) | The **Low** graphics preset; `[dlss] upscaler` = FSR 3 or DLSS if you have the files; dynamic resolution | Low renders at half size per side, lowers shadows to 1024, uses the handheld quality and turns down reflections, ambient occlusion, crowd and scenery detail |
| **Little video memory** (6 GB or less) | Keep `[gfx] texture_detail`, `astc_bc` and `residency` at `auto`; lower `[fefw] shadow_size` | The `auto` values already halve the largest textures and store opaque ones at half size on small cards |
| **A 4-core CPU, or an older one without FMA3** | Leave the CPU keys at `auto`. If loading still stutters, try `[nvn] compile_pace_ms = 12` | `replay_threads`, `gpl_cold` and the compile thread counts already scale down on small CPUs (`wait_spin` is now on with 4 cores and SMT: it measured faster there). Set up builds the compatible game code for CPUs without FMA3 by itself |
| **A fast CPU with 8 or more cores** | Nothing: `wait_spin` and `replay_threads = 2` are on for you | |
| **An Intel GPU** (Arc or integrated) | Nothing. Don't copy old test lines into your ini | `[gfx] intel_compat = auto` turns off the paths that lost the GPU on Intel. A line you set by hand undoes that |
| **An AMD GPU** | Nothing. If you see corrupted pictures, report it with your log | The tracked GPU barrier set (`[nvn] dispatch_barriers`, `game_barriers`) has only been tested on NVIDIA |
| **An RTX 20 or 30 card with DLSS** | Leave `[upscale] dlss_preset_auto` on | It picks DLSS model E, which costs these cards less GPU time than the newer default model |
| **An ultrawide monitor** | Pick your output in the 21:9 or 32:9 group; `[fefw] ultrawide_images` = `fill` or `fit` | `fill` crops full-screen pictures to cover the screen, `fit` keeps them whole with bars |
| **An HDR TV or monitor** | `[hdr] mode = auto` | The game's own HDR picture, as on a Switch 2 on an HDR TV |
| **A 120 Hz or faster display** | `[fefw] fps120 = 1` (F1 > Frame rate) | `frame_fixes` keeps capes, hair, physics, dialogue typing and the map at their real speed at 60 and 120 fps |
| **A handheld PC** (Steam Deck, ROG Ally, Legion Go, MSI Claw) | The **Handheld** graphics preset; a new install picks it by itself on the ones it recognizes. **Low** if it is still too slow. Docked to a 4K TV, or on the first Legion Go's 2560x1600 screen, set `[fefw] output = 1080p` | 3D at 540p, as the console's own handheld mode, with lighter shadows and effects. Outputs above 1080p render at half their size, which is more than 540p. Not measured on a handheld yet, so please tell us how it runs |

## Mods

Mods go in the `mods` folder of the game folder (`[fs] mods`), one folder per mod, in the layout the emulators use
(`mods/<name>/romfs`, `mods/<name>/exefs`). The launcher's **Mods** page and **DLC / Mods** on the title screen switch them on and off.
The defaults handle mods made for Eden, yuzu, fefw-recomp and EmblemWeave the way those do, so most players change nothing here.

| Key | Default | What it does | Change it if... |
|---|---|---|---|
| `[fs] mods` | `mods` | The mods folder | You keep mods elsewhere |
| `[fs] mod_priority` | `first` | When two mods have the same file, the mod whose folder name sorts first wins, as on Eden | A mod pack was made for the old order: `last` |
| `[fs] dlc_mods` | `true` | Mods in a folder named after a DLC's ID change that DLC's files, as on Eden | `false` if a mod breaks a DLC and you want to rule this out |
| `[fs] romfs_ext` | `true` | Mods' `romfslite/` folders and `romfs_ext/` file removals and patches are used, as on Eden | `false` to rule them out while hunting a problem |
| `[fs] dll_mods` | `true` | Code mods (`*.dll` in a mod's `exefs/`) are loaded | `false` to rule out code mods while hunting a crash |
| `[fs] sd_card` | `true` | The game sees an SD card: the `sdmc` folder next to the game (`[fs] sd_card_dir`), as on Eden. Mods that save their own files there (saved looks, presets) keep them | `false` for no SD card, as before |
| `[fs] sd_card_dir` | `sdmc` | The folder used as the SD card | Another folder, for example to share one with Eden |
| `[fefw] mod_menu` | `true` | **DLC / Mods** on the title screen | `false` for the game's own DLC entry |
| `[gfx] mods_key` | `F8` | Shows the Mods window, where code mods put their panels | Another mod uses F8 |
| `[memory] unmapped_access` | `zero` | A mod that reads memory nothing is mapped at reads zeros, as on the emulators, instead of crashing | Leave it |
| `[mods] bss_patches` | `true` | A code patch may give main's zeroed memory (`.bss`) starting values, as on Eden | `false` if such a mod misbehaves and you want to rule this out (then run Set up) |
| `[mods] module_patches` | `true` | Code patches made for the game's system code files (`sdk`, `subsdk`, `rtld`) are used, as on Eden, not only patches for the game's main code | `false` if such a mod misbehaves and you want to rule this out (then run Set up) |
| `[mods] layered_exefs` | `true` | A mod may ship whole game code files (`main`, `sdk`, ...) instead of patches, as on Eden; they're used when they match your game's version | `false` if such a mod misbehaves and you want to rule this out (then run Set up) |
| `[mods] cross_file_jumps` | `true` | Code mods made for emulators that jump between the game's code files work as they do on Eden | `false` if such a mod misbehaves and you want to rule this out (then run Set up) |
| `[mods] interp_fallback` | `true` | Mod code the game wasn't built for in advance still runs (slower), instead of the game stopping with "not a known function" | `false` only to see where a mod reaches such code (the game then stops there) |
| `[mods] patch_rules` | `emulator` | Code patches made for emulators (`.pchtxt`, `.ips`) patch the same bytes as on Eden | A patch made for fefw-recomp or EmblemWeave works there but not here: add `patch_rules = recomp` to that mod's `mod.ini` (or set `recomp` here for every mod), then run Set up |

Being tested (off by default, for mods that behave differently here than on Eden): `[fs] mod_name_case = exact`,
`[mods] exefs_order = case_sensitive` and `[memory] unmapped_eden = true`. CONFIG.md explains each one.

## 3D Renderer and glow

Choose **3D Renderer** in the launcher's **Graphics** category, **F1 > Graphics** or **Recomp Options > Graphics**. Restart the game to switch.

- **Game** is the default (`[gfx] own_renderer = 0` in `ObeliskChamber.ini`). It draws glow in pixels, so the glow looks narrower at higher resolutions.
- **Tessera** (`own_renderer = 1`) is our experimental renderer for 3D scenes on updates 131072 and 1.2.0. Menus and movies stay the same. If the game detects a problem starting Tessera, a notice and F1 explain why Game is drawing the scene. Your choice stays saved.
- **Glow** changes live in Tessera. **Wide (Console)** (`[gfx] own_glow_width = console`, the default) keeps the console look at high resolutions. **Narrow** (`picture`) follows the size of the drawn pixels. The difference is easiest to see around bright lights at 4K.

Tessera needs more video memory than Game: about 7 to 17 % more in our measurements on a 24 GB card at 1080p and 4K. On an 8 GB card we ran it only at 1080p, where it had enough. If it runs short, lower **Render scale** or the output size, or go back to Game.

Open **F1 > Graphics > Live render state** to see which renderer drew the scene. With Tessera enabled, **F7** cycles through Game, a split view and back to Tessera. The comparison does not change your saved choice. If the picture goes black or play becomes unstable, choose **Game** in the launcher and restart.

The 3D renderer is separate from the game's own HDR mode (`[hdr] mode = auto`) and the audio renderer.

**Reflections** works with both renderers on 1.2.0. On update 131072, Tessera uses room reflections and ignores this row when matching presets. Applying a preset still saves its reflection setting for when you switch back to Game. Presets never change the renderer or glow. Until you restart, the in-game controls follow the current renderer.

**Scene shading rate** works on supported GPUs with either renderer. Tessera applies it immediately to opaque scenery. Characters, cutouts, fades, shadows and UI keep full detail. Game can require one restart to enable the feature if you started without a shading rate setting. Larger groups of pixels can save GPU time at the cost of fine detail.

## Graphics presets

A preset is not a key of its own. Picking one (launcher **Graphics** category, F1 **Graphics**, or Recomp Options **Graphics**) writes
the seven keys below. Render scale, shadows and quality change while playing. Restart for reflections, ambient occlusion,
crowd detail and scenery detail. The menus show **Custom** when the settings do not match a preset.

| Key (`[fefw]`) | Low | Handheld | Medium (the console's settings) | High | Ultra |
|---|---|---|---|---|---|
| `render_ratio` | 0.5 | handheld (0.75 at 720p, 0.5 from 1080p) | 0 (the game's own, 0.5) | 0.67 | 1.0 (DLAA) |
| `shadow_size` | 1024 | 0 (1536) | 0 (2048) | 2048 | 2048 |
| `quality` | handheld | handheld | console | docked | docked |
| `reflections` | reduced | reduced | full | full | full |
| `ambient_occlusion` | 0 | 0 | 1 | 1 | 1 |
| `crowd_detail` | reduced | full | full | full | full |
| `scenery_detail` | reduced | reduced | full | full | full |

## Picture and graphics detail (`[fefw]`, `ObeliskChamber.ini`)

| Key | Default | What it does | Change it if... |
|---|---|---|---|
| `output` | `screen` in a new install, else `console` | The game's output size: `screen` (the display the game starts on, ultrawide too), `console` (2560x1440 docked), `720p` to `2160p`, `window`, or a `WxH` | The game is too heavy at your screen's size (pick a smaller one), or your install is from before `screen` was the default. The size sets the picture's shape, not the window |
| `render_ratio` | `0` | Render size as a share of the output per side (0.25 to 1.0). `0` is the game's own 0.5; `handheld` renders 540 lines, at least half per side | Lower it on a slow GPU. `1.0` on a fast one: the upscaler then only anti-aliases. `0.98` looks nearly the same; with DLSS it runs DLSS's scaling mode instead of DLAA and was slightly faster at 4K (desktop, 5 runs a side) |
| `render` | empty | A fixed size `WxH` overrides Render scale. Tessera leaves the scene to Game if the effective aspect ratio differs from the output by more than 2% | F1 > Graphics shows the next size. Use Clear beside Fixed render size to restore Render scale |
| `shadow_size` | `0` | Shadow map size, 512 to 8192. `0` is the game's (2048 docked) | Lower it on a slow GPU or with little video memory; 4096 or 8192 are a little sharper but very heavy, so no preset uses them |
| `quality` | `console` | `docked` keeps docked shadows and detail everywhere; `handheld` uses the console's handheld cuts | `handheld` on a slow GPU |
| `reflections` | `full` | Water reflections in Game and Tessera on 1.2.0. `full` uses the place’s settings, `reduced` limits each ray to eight steps and `off` keeps the environment lighting. Update 131072 shows only environment reflections. Next start | Lower this if water scenes are slow. With Game on update 131072, `off` saved about 0.15 ms per frame on a 3090 Ti with no visible change |
| `ambient_occlusion` | `1` | `0` turns off the game's SSAO (flatter corners). Next start | Slow GPUs |
| `crowd_detail` | `full` | `reduced`: crowds switch to simpler models twice as soon. Next start | Busy towns on a slow CPU or GPU |
| `scenery_detail` | `full` | `reduced`: scenery detail steps down at 60 % of the distance. Next start | Slow GPUs |
| `camera_speed_pad` / `camera_speed_mouse` | `1` | How fast the right stick / the mouse turns the camera, on top of the game's own Camera Speed settings. The menus offer 10 % to 300 % (live in F1 > Display and Recomp Options > Display); the ini takes 0.1 to 5.0. The mouse factor applies while the game is in its mouse controls | The camera turns too slowly or too fast even at the ends of the game's own slider |
| `ultrawide` | `auto` | On an output wider than 16:9, shows more of the world while menus and HUD stay 16:9 in the centre | `off` if you want the 16:9 picture stretched across the screen |
| `ultrawide_images` | `fill` | Full-screen pictures (illustrations, loading and title screens) on a wide output: `fill` (cover the screen, crop top and bottom; the bird time quiz frame's sides go to the screen's edges, orbs with them), `fit` (whole picture, bars at the sides) or `stretch` (the old look) | You prefer to see the whole picture: `fit` |
| `ultrawide_perch` | `slice` | The bird time quiz on a wide output with `ultrawide_images = fill`: `slice` (frame sides at the screen's edges, orbs with them, the whole frame height) or `zoom` (zoomed whole, top and bottom cropped) | You prefer the old zoomed look: `zoom` |
| `ultrawide_map_edge` | `soft` | The world map's art on a wide output: `soft` (its edge at the screen's side band fades out) or `hard` (a hard line, as before) | You prefer the hard edge: `hard` |
| `ultrawide_hud` | `centre` | Where the HUD goes on an output wider than 16:9: `centre` (with the menus), `edges` (the unit and terrain windows, minimaps, button guides and the title menu at the screen's sides) or `21:9` (at the sides of a 21:9 area, for 32:9 screens) | You want the HUD at the sides of an ultrawide screen, as in most PC games |
| `rt_pool_overflow_mb` | `3072` | Room past the game's render-target pool for large outputs | Leave it. Only lower it if memory is very tight and you play at 1080p |

In **Display**, **Keep Aspect Ratio** (`[display] keep_aspect` in `controls.ini`, on by default) preserves the shape of the output, including ultrawide. Black bars fill any unused space. Turn it off to stretch the picture to fill the window. The picture and mouse area change together without a restart.

Texture filtering (anisotropic filtering) is `[display] anisotropy` in `controls.ini`: `0` (the game's own), `2`, `4`, `8` or `16`. Higher makes floors and walls seen at a slant sharper for a little GPU time. It changes live in F1 (Graphics > Picture), Recomp Options (Graphics) and the launcher's **Graphics > Advanced settings**.

### Texture memory (`[gfx]`)

| Key | Default | What it does | Change it if... |
|---|---|---|---|
| `texture_detail` | `auto` | `half` keeps big textures without their largest level (about 1.9 GB less video memory). `auto` picks `half` under 9 GiB of video memory | You have an 8 GB card that runs out: force `half` |
| `astc_bc` | `auto` | `bc1` stores textures proven opaque at half the size of BC7. `auto` uses it on integrated GPUs and small cards | You want to save video memory on any card: `bc1`. Smooth gradients lose a little precision |
| `astc_quality` | `high` | `high` sharpens textures in the background after first use and caches them | `fast` on a weak CPU to skip the background re-encode |
| `astc_gpu` | `auto` | Textures are converted on the GPU, except on integrated GPUs (on the CPU there) | Leave it. `off` only to troubleshoot |
| `astc_gpu_load_ms` / `astc_gpu_load_s` | `8` / `3` | For 3 s after a load, the texture queue gets at least 8 ms of GPU a frame, so textures pop in sooner | A weak GPU and the seconds after a load feel slow: `astc_gpu_load_ms = 0` restores the old behaviour |
| `residency` | `auto` | Gives back video memory of textures no longer drawn when near the budget. Off on Intel, and on NVIDIA cards with 24 GB or more (it costs some GPU time there and isn't needed). If a very long session on such a card gets slower, set it to `1` | Leave it |
| `amd_overallocation` | `true` | On AMD, lets the game allocate past the video memory size (Windows moves the rest to system memory) | Leave it |

## Frame rate and timing

| Key | Default | What it does | Change it if... |
|---|---|---|---|
| `[fefw] fps60` / `fps120` | `0` / `0` | Gameplay at 60 or 120 fps at the right game speed (`fps120` wins) | Your PC and display can hold 60 or 120 |
| `[fefw] fps240` | `0` | File-only 240 fps test target. F1 and Recomp Options show it when active. Choosing a normal rate or restoring defaults clears it | Measuring how far your CPU goes; not for normal play |
| `[fefw] frame_fixes` | `1` | At 60 and 120 fps, systems made for 30 fps keep their real speed: capes and hair, physics, cutscene camera shake, animation eases, map markers, menu timers, dialogue typing. Live in F1 | Set `0` only to compare. Without it those systems run 2x fast at 60 and 4x at 120 |
| `[fefw] frame_fixes_skip` | empty | Groups to leave alone: `dt`, `shader`, `physics`, `cloth`, `quake`, `anim`, `map`, `ui`, `text` | You're narrowing down a problem for a report |
| `[fefw] cloth_gravity` | `match` | How gravity and wind on capes and hair are scaled at 60 and 120 fps. `match` keeps hair and capes hanging where they hang at 30 fps. `accel` is the rule up to 0.3.1, where a high ponytail or braid stood up (#160) | Set `accel` only to compare |
| `[fefw] smooth_step` | on with fps60 / fps120 | Spreads the game's catch-up time over frames | Leave it |
| `[fefw] portrait_smooth` | `0` | Talk portraits move every frame at 60 and 120 fps instead of in 30 Hz steps (head and body; blinks and mouth shapes are image swaps and look the same). Needs Set up after updating; read at start | You play at 60 or 120 and want smoother talk portraits |
| `[fefw] cursor_real_time` | `1` | The map cursor keeps its speed when the game runs below its target | Leave it |
| `[fefw] real_step` | `move` | Units walking, the map camera and other map movement keep their speed when the game runs below its target (e.g. 80 fps with `fps120`), instead of slowing down. `ui` (fades, timers) and `demo` (cutscenes, combat effects) can be added as a comma list, or `all`. Needs Set up after updating | `off` only to compare; add `ui,demo` to try those too |
| `[nvn] dynres`, `dynres_target`, `dynres_min` | `false`, `0`, `0.7` | Dynamic resolution lowers the render size in 10 % steps when the frame rate drops below the target. Needs an output size other than Console. Tessera can pause briefly at each step. Recomp Options > Frame Rate or F1 > Graphics | Slower GPUs that hold the target most of the time but dip in busy areas |
| `[nvn] dynres_host` | `true` | Game can resize textures on the host. Tessera always rebuilds render targets because host scaling cannot resize its scene. Your Game preference is kept | Restart after changing the method. F1 > Graphics > Live render state shows the 3D renderer, actual sizes and upscaler |
| `[latency] mode` (`controls.ini`) | `off` | NVIDIA Reflex or AMD Anti-Lag 2 | You want lower input delay. Needs a restart |
| `[latency] frames_ahead` | `1` | With low latency enabled, wait until at most this many earlier frames are still waiting for presentation. Frame generation disables low latency and this wait. Set this in `controls.ini` and restart. The game ignores overrides in `ObeliskChamber.ini` and the environment | Choose 0 to 3, or −1 to disable this wait |

Both menus offer **Dynamic Target** values up to the chosen gameplay rate (30, 60 or 120 fps). A lower pacing limit also caps the target while playing. If you lower the gameplay rate, your higher saved target returns when you raise the rate again.

## Upscaling and HDR (`controls.ini` unless noted)

In **Recomp Options > Display**, highlight **HDR Settings** or **Picture Filters**. Choose a setting with Left or Right and press Confirm. **Gameplay resumes** so you can judge the undimmed picture. The small panel above the HUD takes input while the game world continues to run. Up and Down select a setting, Left and Right adjust it, and B or Esc closes the panel. Changes save as you go.

You can also confirm **Filter**, **Colour Blind Filter** or **Filter Strength** directly, or choose **F1 > Graphics > Adjust over gameplay**. The value on the top row is your saved choice. The lower left shows the active output. For example, Auto can be selected while SDR is active.

**HDR output** can change during gameplay. Both HDR choices use the game's own HDR picture and the same calibration. Switching output formats may pause the game briefly.

- **Off** keeps the game in SDR.
- **On** requests HDR whenever the display driver offers an HDR signal. This leaves the operating system's HDR setting unchanged.
- **Auto** (default) checks whether the operating system has HDR enabled for the current display. The game checks again when the window moves to another display or the system reports an HDR change.

**Signal** selects how the display receives the picture. HDR10 and scRGB should look alike. Auto prefers HDR10, which preserves the original picture exactly at neutral settings. If the chosen signal is unavailable the game tries the other HDR signal, then SDR.

For the original HDR picture, start with **Highlights to peak** on, **Highlight boost** at 1, **Shadow depth** set to Original, **Wider colour** at 0 and neutral picture filters. The game reads **Peak brightness** and **Paper white** as the display levels. Try raising Highlight boost while looking at sunlight or fire. Turning Highlights to peak off limits highlights to paper white and keeps the boost setting. Boost, Shadow depth and Wider colour affect the finished picture, including the HUD.

**UI brightness** in Recomp Options and F1 shares the 0–10 slider in the game's **Brightness** menu. The game saves this value with its own settings. If the slider hasn't loaded yet, the panel directs you to the Brightness menu.

Existing `native` and `game` settings load as **On**. Those modes used to ignore saved values for Signal, Highlight boost, Shadow depth and Wider colour. They now apply, even if you saved them while trying another mode. For the previous picture, select **HDR10** and use the original settings above. The old `gt_tonemap` and `ui_nits` settings have no effect on the game's HDR picture.

| Key | Default | What it does | Change it if... |
|---|---|---|---|
| `[dlss] upscaler` (`ObeliskChamber.ini`) | `taau` | The upscaler behind the game's own DLSS calls: `taau` (built in, no files), `dlss`, `fsr3`, `xess`, `bilinear`, or `auto` (the best one whose files are there). F1 > Upscaler | You have the DLSS, FSR 3 or XeSS files (see the README) |
| `[upscale] fsr_version` (`ObeliskChamber.ini`) | `auto` | Which FSR the FSR 3 upscaler asks AMD's library for: `auto` (FSR 4 on RX 9000 cards whose driver has everything it needs, else 3.1), `3.1` or `4`. FSR 4 is AMD only and very slow on older AMD cards. Recomp Options > Graphics > FSR Version on RX 9000 cards (with the FSR 3 or Auto upscaler), applies at once | You have an RX 9000 card and want to compare the two |
| `[dlss] preset` (`ObeliskChamber.ini`) | unset | DLSS model override. When unset, the menus use `[upscale] dlss_preset` (`default`, `e`, `f`, `j`, `k`, `l`, `m`). F1 shows the requested model and its source | You want a specific look or speed |
| `[upscale] dlss_preset_auto` | `true` | With no model chosen, RTX 20 / 30 cards use model E | You'd rather have the library's default model on an RTX 20 / 30 |
| `[upscale] mode` | `off` | Spatial upscaling of the final picture to the window: `fsr1` or `nis`. Fortune's Weave upscales its own scene, so the temporal modes (`fsr3`, `dlss`, `dlaa`, `xess`) are ignored here | You render below your window size and want it sharper |
| `[upscale] sharpness` | `0.8` | FSR 1 / NIS / FSR 3 sharpening, 0 to 1 | Taste |
| `[dlss] frame_gen` (`ObeliskChamber.ini`) | `0` | Frame generation: `dlss` (RTX 40+) or `fsr3` | You have a 120 Hz+ display and the files |
| `[hdr] mode` | `auto` | `off` uses SDR, `on` requests the game's HDR, and `auto` follows the display's HDR setting | Use `on` if HDR detection fails on your HDR display |
| `[hdr] peak_nits` / `paper_white_nits` | `0` / `0` | `0` takes your display's peak and Windows' SDR brightness | Your display reports wrong levels |
| `[hdr] native_highlights` | `1` | 1 enables highlights above paper white and 0 limits them to paper white | Compare the highlight range live |
| `[hdr] highlight_boost` | `1` | 0 to 2. 1 keeps the original highlights. Higher values brighten highlights towards the display peak | Adjust bright details without lifting midtones |
| `[hdr] sdr_gamma` | `srgb` | 2.2 deepens shadows. `srgb` means Original and 2.2 affects only the dark end of the picture | Dark scenes look washed out |
| `[hdr] gamut_expand` | `0` | 0 to 1. Wider colour expands saturated colours while preserving greys. Expansion stays within BT.2020 | You want more vivid reds, greens and blues in HDR |
| `[picture] exposure` | `0` | Brightness of the whole picture in camera stops (-2 to 2); bright parts roll off to white (SDR) or your peak (HDR) instead of clipping. Applies in SDR and HDR, including menus. F1 > Graphics > Picture | The game looks too dark or too bright overall |
| `[picture] shadows` / `highlights` | `0` / `0` | From -1 to 1, darken or brighten dark or bright tones by up to one stop. Shadows affects all dark colours and fades out at middle grey. Black stays black. | Try Shadows on shaded clothing or inside a doorway. Use Highlights for bright areas. |
| `[picture] highlight_saturation` | `1` | 0 to 2: below 1 bright tones fade toward white, above 1 they keep more colour | Bright lights and skies look too coloured or too washed out |
| `[picture] dither` | `0` | `1`: a fine grain of one code value against banding in smooth gradients (skies, fog), where the colours were worked on (HDR, or any picture setting). By moistman7 in fefw-recomp | You see steps in skies or fog |

## Loading and texture streaming (`[nvn]`, `ObeliskChamber.ini`)

These came from Stephen Jayakar's performance fork and later ports. They decide how textures arrive when an area loads. The defaults
are tuned; change them only if you know what you're testing.

| Key | Default | What it does | Change it if... |
|---|---|---|---|
| `tex_async` | `standin` | A texture without its data yet is drawn with a quick stand-in while a background job makes the real one. The render thread never reads the disk cache | Leave it. `off` only to troubleshoot |
| `pool_upload_ms` / `pool_upload_burst_ms` | `6` / `24` | Milliseconds per frame shared by Game and Tessera for first texture uploads, more while a backlog streams in. Rewrites go through immediately | A slow CPU and long load-in stutters: try lower values (smoother, slower pop-in) |
| `bound_upload_defer` | `false` | `true` also spreads out the uploads a model on screen needs, which made models show black for a split second after loads | A weak PC with a long single frame after loads, if you don't mind the black flash |
| `staging_ring_mb` | `256` | One persistent upload buffer instead of a new one per texture | Leave it. Lower it only if RAM is very tight |
| `tex_prep_mb` | `1024` | Memory that finished background texture results may hold | Lower it on a 16 GB PC that runs short of RAM |
| `standin_keep`, `standin_copy`, `standin_rows`, `gpu_standin_rows`, `tex_prep_keep_promised` | `true` | Cheaper stand-ins that stay until the real texture is ready | Leave them |
| `mirror_spare` | `true` | The next 64 MiB GPU memory chunk is made ahead on a worker, not on the render thread at area arrivals | Leave it |
| `untile_import` | `false` | `true` would import a whole 64 MiB chunk on the render thread for a GPU untile (16 to 90 ms) | Leave it |
| `pool_mirror` | `on` | GPU copies of memory pools that draws read (launcher / F1 "Faster GPU memory") | `off` only to troubleshoot |
| `[memory] freeze_table` | `true` | Finds the pages to protect during a memory import from the heap's page table (the old way caused 140 to 500 ms hitches) | Leave it |

## Shaders (`[nvn]`)

| Key | Default | What it does | Change it if... |
|---|---|---|---|
| `prewarm` | `true` (F1 "Prepare shaders ahead") | Records and builds shaders ahead of their first use | Leave it on |
| `shader_pack_all` / `shader_pack_resident` | `true` / `true` | The whole shader pack stays in memory (about 175 MB), so no shader file is read during play | A 16 GB PC short of RAM: `shader_pack_resident = false` (shader loads then read the disk) |
| `compute_async` | `prebuild` | Compute pipelines are built ahead on background threads | Leave it |
| `prewarm_wait` | `false` | A draw whose shader is still building is skipped for a frame instead of waited for | `true` if you see a missing object for a frame and would rather have a stall |
| `gpl_cold` | `auto` | Compiles shaders the game has set but not drawn yet. `auto`: on with more than 8 hardware threads | A 6 to 8 thread CPU with first-use stutter: try `true` |
| `gpl_threads` / `prewarm_threads` | a quarter of the CPU's threads, 1 to 6 | Background shader build threads (below normal priority) | Leave them |
| `gpl_burst_threads` | `2` | Extra threads that only take urgent shader jobs | Leave it |
| `compile_eco` | `auto` | Shader build threads go to the efficiency cores on Intel 12th gen+ style CPUs | Leave it |
| `compile_pace_ms` / `compile_pace_after_ms` | `8` / `20` | When a frame runs late, background shader work steps aside so the game gets the cores. Never for work a draw waits for | A small CPU with load stutter: raise `compile_pace_ms`. `0` turns it off |

**Lighting shader edit (made by Set up for everyone).** Set up takes your translated copy of the game's lighting shader (the most expensive single draw of a frame), decompiles it, removes work that
does not change the picture, and compiles it again:

- reflection probes that do not reach a pixel are skipped (the result is the same);
- the soft sun shadow is sampled in full (25 samples) only at shadow edges; elsewhere 5 samples decide. A shadow thinner than the
  filter could change.

Measured on an RTX 3090 Ti at 4K DLAA: the lighting pass went from about 1.85 ms to about 1.3 ms, and a walk through the town gained
2 to 3% in frames per second with no visible difference. It used to be an
experimental box on the Set up page; it is now made for every player (existing installs get it the next time Set up runs, in a few
seconds; nothing else is rebuilt). It has been measured on NVIDIA only, so by default the game uses it on NVIDIA GPUs only; on AMD and Intel
it should give the same picture, but the speed gain is not measured (`[nvn] edited_shaders = true` in `ObeliskChamber.ini` uses it on
any GPU). The edited shader is written to `shader_cache/edited` beside the translated ones, which stay as they are.

This edit only affects **Game**. If the lighting looks wrong with Tessera enabled, press **F7** to compare the two renderers.
To try Game's original translated shader, set `[nvn] edited_shaders = false` and restart.

Linux: the native version brings the two programs this step needs. With the Proton package it needs Linux versions of
`spirv-cross` and `glslang` on the PATH; without them it does nothing.
If the edit does nothing, the Set up log says why: the tool leaves alone a
shader it was not written for (another game version, or `[setup] intel_shaders`).

**NVIDIA: the driver's shader cache size.** Besides the game's own caches (`pipeline_cache.bin` and the shader pack), NVIDIA's driver keeps
compiled shaders on disk, up to a size you choose in the **NVIDIA app > Graphics > Global Settings > Shader Cache Size** (older drivers:
NVIDIA Control Panel > Manage 3D settings). Leave it at **Driver Default** or larger. **Disabled** or a small size makes the driver throw
compiled shaders away, so the stutter of first use comes back on the next start; Disabled is only a step in NVIDIA's procedure for clearing
the cache, not a setting to keep. A driver update clears this cache by itself, so the first session after one may stutter a little more.

## CPU and threads

| Key | Default | What it does | Change it if... |
|---|---|---|---|
| `[nvn] replay_threads` | `auto` | `2`: a worker thread makes the render thread's Vulkan calls. `auto` picks 2 with 6 or more physical cores, 1 below | A 4-core CPU stutters with `2` forced: set `1`. A 4-core CPU with a slow GPU might gain from `2`: try it |
| `[nvn] replay_batch` | `16` | Calls handed to that worker at a time | Leave it |
| `[kernel] wait_spin` | `auto` | Game threads `main` and `Basic_Worker` spin 30 µs before sleeping, cutting wake-up delay. `auto`: on with 8 or more physical cores, or 4 or more with SMT (8+ threads) | A laptop on battery or a handheld: `false` saves a little power |
| `[kernel] spin_us`, `lock_spin_us`, `spin_threads`, `lock_spin_threads` | set by `wait_spin` | The spin times and the threads they apply to | Only for testing |
| `[sched] pool` | `all` | (Experimental tab) `fast` keeps the game's threads off the E-cores on an Intel CPU with 8 P-cores and E-cores (i7/i9 12th-14th gen desktop); no effect on other CPUs yet. One test batch gained, a second was within noise | Try `fast` on such a CPU; set `all` back if it is no better |
| `[sched] starvation_lean` | `true` | A cheaper guard for starved threads | Leave it |
| `[gfx] texture_eco` | `true` | Texture conversions off the render thread run in efficiency mode | Leave it |
| Environment `FEFW_HLE_CULL_SCREEN`, `FEFW_HLE_CULL_LOOPS`, `FEFW_HLE_OBJECT_PASSES`, `FEFW_HLE_PHYSX_RAYCAST`, `FEFW_HLE_PHYSX_SWEEP`, `FEFW_HLE_G3D_BONES` | on | Native versions of some of the game's busiest main-thread code (culling, world object updates, collision queries, bone axes); 1-3 % more fps where the CPU is the limit | Something looks or behaves wrong (objects popping, walking through walls, twisted limbs): set the matching one to `0` before starting the game (Steam: `FEFW_HLE_G3D_BONES=0 %command%`) and report it. A mod that patches one of these functions keeps the game's own code automatically |
| Environment `FEFW_HLE_SMALL_ALLOC` | on | The game's many tiny memory requests are served by our own code; loads about 5-10 % shorter | The game crashes or behaves wrong after a load: set `FEFW_HLE_SMALL_ALLOC=0` before starting the game (Steam: `FEFW_HLE_SMALL_ALLOC=0 %command%`), and if that helps, report it |

## Experimental features

Some features are finished but not tested widely enough to be on for everyone. They are off by default and listed together in one place:
**Settings > Experimental** in the launcher and the **Experimental** tab of the F1 menu (the same list, from
`runtime/docs/experimental.json`). Each row says what it does, how it was tested and which GPUs it is meant for; rows for another GPU maker
are greyed out in the launcher once the game has run once (it records the GPU in `ObeliskChamber_gpu.json`).

- Turning a row on writes its key into `ObeliskChamber.ini`; turning it off removes the key again, so the normal default applies.
  **Turn all off** removes every one of them.
- Most need a restart of the game; the F1 tab says so on the row. `[sched] pool = fast` (performance cores only, hybrid CPUs) is one of them. `[setup] intel_shaders` needs **Set up** run again, so it is shown in
  the launcher only.
- When any is on, the log's first lines, the freeze dump and the crash report list them, and the launcher's Play page shows a chip.
  Turn them off before reporting a bug, unless the bug is about one of them.
- A feature stays in the list for at most two releases: by then it becomes a normal setting or is removed.

## GPU work (`[nvn]`)

All of these are on by default on NVIDIA and AMD. On Intel, `[gfx] intel_compat` sets the first five to their safe value.

| Key | Default | What it does | Change it if... |
|---|---|---|---|
| `dispatch_barriers` | `tracked` | Compute work that shares nothing runs side by side instead of behind a full barrier | Corrupted pictures on AMD: try `full` and report it |
| `game_barriers` | `tracked` | The game's own barriers are kept only where they protect something | Same as above |
| `batch_ubo_updates` | `true` | A run of uniform-buffer updates gets two barriers instead of two each | Same as above: `false` |
| `feedback_levels` | `true` | Feedback copies (bloom chains) copy only the levels they sample | Same as above: `false` |
| `depth_ro_sticky` | `true` | Draws that don't touch depth stay in a read-only depth pass | Same as above: `false` |
| `lean_draws` | `true` (`false` on Intel) | A lighter per-draw path | Leave it |
| `out_memo_dirty`, `out_prog_dirty`, `out_memo_held` | `true` | A draw re-checks only the buffer slots that changed since the last check (about 0.2 ms a frame of render thread) | A corrupted picture: `out_memo_dirty = false` and report it |
| `reserved_sampler` | `true` | Texture fetches the game samples with filtering get a smooth sampler (fixes blocky clouds) | Leave it |
| `float_atomic_add` | `true` | The lighting compute shader uses the GPU's own float add instead of a retry loop | Leave it |
| `int_view_nearest` | `true` | Integer textures get the unfiltered sampler Vulkan requires | Leave it |
| `camera_patch_cached` | `true` | Faster camera block patching with an upscaler | Leave it |
| `reaper` | `true` | Vulkan objects are destroyed on a low-priority thread instead of the render thread | Leave it |
| `split_submit_ms` | `0` (off) | Long submissions go to the GPU in parts, so the GPU starts sooner (Experimental tab) | A GPU-bound PC (4K): try `auto` (the Experimental tab sets it); `1` or `2` split every N ms |
| `astc_gpu_hints` | `false` | The GPU transcodes game textures with a shorter search, so the burst after a load is shorter; GPU-transcoded textures are not saved to the texture cache while it is on (Experimental tab) | RTX 3090 Ti at 4K: area 1 1% low +22.9%; RTX 3070 Laptop: no change. On a slow or integrated GPU leave it off |
| `narrow_pass_conflicts`, `narrow_copy_barriers` | `true` | Barriers between passes on the same target and after texture copies wait only for that kind of work (GPU time -2% at 4K on an RTX 3090 Ti) | Corrupted pictures: `false` and report it |
| `narrow_transfer_pass_ends`, `narrow_shadow_barriers`, `narrow_update_barriers` | `false` | The same for barriers around copies, clears, compute shadow copies and uniform updates. No gain measured on NVIDIA | AMD or Intel testers: turn them on in the Experimental tab and compare |
| `stat_counters` | `always` | The game's statistics counters are written every time (`once` saved 30 µs a frame but could hang) | Leave it |
| `shading_rate` | unset | Coarser shading for chosen draws | Expert use; see CONFIG.md |

## Intel (`[gfx]` and `[nvn]`)

| Key | Default | What it does | Change it if... |
|---|---|---|---|
| `[gfx] intel_compat` | `auto` | On every Intel GPU: turns off `lean_draws`, `residency`, `batch_ubo_updates`, `feedback_levels` and `depth_ro_sticky`, and uses full barriers. These lost the GPU at the title screen on Arc (issue #81) | Only to test on Intel: `0`. Any of those keys set by hand still wins |
| `[nvn] pool_slabs` | `auto` | Small memory pools share one 16 MiB import. Off on Intel | Leave it |
| `[setup] intel_shaders` | `false` | Set up translates the shaders the way Ryujinx does for Intel GPUs: 64-bit float math done in 32-bit, no barriers inside branches (issue #81) | Intel Arc or iGPU testers only: turn it on in the launcher's Experimental tab (or set `true` in `ObeliskChamber.ini`), then press **Set up** (it translates every shader again). Report whether the game gets further than before |

## AMD testing (`[gfx]`)

Both keys are off by default, listed in the Experimental tab, and meant for testing on AMD Radeon cards. Turn on one at a time and compare the frame rate and the picture
(an A/B with `tools/perf/ab_run.ps1` if you can), then report it.

| Key | Default | What it does | Change it if... |
|---|---|---|---|
| `rt_no_storage` | `false` | Render targets the game marked compressible are made without storage usage, so AMD's colour compression can stay on | An AMD tester: try `true`. A missing effect or black area means a shader did store to one: report it with the log |
| `image_format_lists` | `false` | Images that are viewed in a second format name those formats when they are made, which also lets the driver keep compression | An AMD tester: try `true` |

## Accessibility

**Recomp Options > Accessibility** (and Mono Audio under **Audio**). The colour filter, camera shake and mono apply at once; motion blur at the next start. Camera shake needs a Set up with this version.

| Key | Default | What it does | Change it if... |
|---|---|---|---|
| `[picture] colour_blind` | `off` | Moves the colour differences your type of colour blindness hides into ones you can see (`protanopia`, `deuteranopia`, `tritanopia`). Greys stay grey; the UI is filtered too | You are colour blind and find colours hard to tell apart |
| `[picture] colour_blind_strength` | `1` | How much of that shift is applied (0 to 1) | The colours look too strong: try `0.5` |
| `[fefw] motion_blur` | `full` | The camera motion blur: `full`, `reduced` (half) or `off` | Motion sickness, or you just prefer a sharper picture in motion |
| `[fefw] camera_shake` | `1` | How much the camera shakes in battles, Gambits, cutscenes and events (0 to 1; `0` = none) | Motion sickness, or shakes bother you |
| `[audio] mono` (`controls.ini`) | `0` | The same sound on every speaker | You hear on one side only, or use one earbud |
| `[fefw] options_accessibility_tab` | `true` | Recomp Options has the Accessibility tab (five narrower tabs) | `false` puts these rows at the end of Graphics, four tabs as before |

## Menus, sound and quality of life

The `[fefw]` keys are in `ObeliskChamber.ini`. The F1 menu saves the `[fps]` and `[audio]` choices in `controls.ini`, which is used
when `ObeliskChamber.ini` doesn't set the same key.

| Key | Default | What it does | Change it if... |
|---|---|---|---|
| `nintendo_buttons` in `launcher.json` | `false` | **Settings > Launcher > Nintendo button layout** puts A on the right, B at the bottom, X at the top and Y on the left. Takes effect on Save and leaves in-game controls alone. | Your controller has Nintendo face buttons and the launcher prompts are reversed |
| `[fefw] system_menu_entry` | `true` | **Recomp Options** under **+ > System** | `false` to hide it |
| `[fefw] native_options` | `true` | Recomp Options is a screen in the game's own style. `false` opens the F1 menu instead | You prefer the F1 menu |
| `[fefw] system_menu_quit` | `true` | **Quit Game** under **+ > System**, after the game's own yes / no prompt (cursor on No) | `false` to hide it |
| `[fefw] save_slots` / `save_slot` | `true` / `Auto` | The latest valid autosave comes first in **Load**. Use **+ > Save** for numbered manual files. **Extras > Delete Save Data** only lists numbered files and asks twice before deleting one. It is disabled when no manual files exist. | `false` for the game's single save |
| `[fefw] autosave_count` | `50` | Keep 1 to 1,000 checkpoints in **Autosaves**, newest first. Each completed autosave replaces the oldest once full. A new game shares the same history. | Change in `ObeliskChamber.ini` and restart. On the next checkpoint, excess history from a reduced limit moves to `autosave-archive`. |
| `[fefw] continue_list` | `true` | **Continue** opens Load with the newest valid autosave selected. Without one, it defaults to the newest valid manual save unless you choose slot order. | `false` to start on `save_slot`, choose a slot with left / right and go straight to its confirmation prompt |
| `[fefw] achievements` | `true` | Achievements in RecompLauncher, when RecompLauncher starts the game. Does nothing otherwise | `false` to send nothing |
| `[fefw] save_notes` | `true` | In **+ > Save**, Y on a slot gives it a name or note (shown on the row) | `false` to turn it off |
| `[fefw] new_game_global` | `false` | New Game joins the existing autosave rotation at its first successful checkpoint. `true` copies the Global file of the slot in use into the new playthrough, as up to 0.3.4 | Leave it: `true` brings back the Part 2 bug of #292 |
| `[fefw] mod_menu` | `true` | **DLC / Mods** on the title screen | `false` for the game's own DLC entry |
| `[fefw] prompt_glyphs` | `1` | Button glyphs in the game's text follow your controller (PlayStation, Xbox, keyboard) | `0` for the Switch glyphs |
| `[fefw] pager_dpad` | `small` | A D-pad for the tutorial's page-turn glyphs with a PlayStation or Xbox pad | Taste |
| `[fefw] mouse_switch_now` | `1` | The game's mouse controls switch on and off at once | Leave it |
| `[fps] show` | `0` | Frame rate counter (F2) | You want it on at start |
| `[screenshot] key` | `F12` | Saves a screenshot in the `screenshots` folder next to the game | Another key, or `none` (Steam's overlay also takes screenshots with F12) |
| `[audio] volume` | `1.0` | Master volume, up to `2.0` (200 %) | Taste |
| `[audio] channels` | `2` | `6` for 5.1 speakers | You have 5.1 |
| `[audio] spatial` | `false` | `true` plays through Windows spatial audio (Windows Sonic / Dolby Atmos for Headphones, turned on in Windows' sound settings); use with `[audio] channels = 6` for surround on headphones | You use headphones with Windows Sonic or Atmos |
| `[audio] upmix` | `off` | `7.1` fills the side speakers of a 7.1 setup from the game's 5.1 surrounds (needs `[audio] channels = 6`) | You have 7.1 speakers |
| `[audio] positional` | `false` | `true` (experimental): our renderer places each 3D sound at its own direction on your speakers instead of the game's front / rear pan: the centre speaker for sounds ahead, and with `[audio] spatial = true` on a Dolby Atmos or 7.1.4 setup the height speakers too. Needs `[audio] channels = 6` (with the default stereo mix nothing is panned) and the native renderer. `log` only writes what it would do to the log. If a scene's 3D sounds stay loud when the game should fade or muffle them, try `[audio] positional_aux_bypass = false` (pans nothing in this game, but tells us the cause) | You have surround speakers or Atmos and want sounds to come from where they are |
| `[audio] positional_camera` | `false` | With `positional = true`: sounds also follow the camera's tilt, so one at the top of the screen sounds higher and one in the middle sounds ahead | You use height speakers and want more from them |
| `[audio] positional_height` | `0.6` | With `positional = true`: how much of a sound's height reaches the top speakers (0 to 1) | Taste; `1.0` for the most height |
| `[audio] night_mode` | `off` | `reduced` or `night`: loud moments like battles turned down, nothing made louder, for playing quietly (Recomp Options > Audio > Night Mode, live) | Late-night play, or dialogue lost under music |
| `[audio] crossfeed` | `off` | `light` or `strong`: on stereo headphones, a little of each side in the other so sounds feel less inside your head (Headphone Crossfeed) | Plain stereo headphones |
| `[audio] balance` | `0` | `-100` to `100`: turns the right or left side down (Balance) | One side louder than the other |
| `[audio] level_center` / `level_surround` / `level_lfe` / `level_height` | `0` | `0` to `-12` dB per speaker group against the fronts (Centre, Surround, Subwoofer, Height Level). Recomp Options > Audio > Speaker Test plays noise on one speaker at a time to set them | Surround speakers or a subwoofer too loud |
| `[audio] mute_unfocused` | `0` | `1` silences the game when its window isn't focused | Taste |
| `[audio] renderer` | `native` | Our own audio renderer. `ryujinx` switches back to the old one (the Ryujinx.Audio port), kept for one more release | Sound breaks, crackles or goes missing: try `ryujinx`, and say so in your bug report |

## Logs for bug reports

The game writes `ObeliskChamber.log` in the game folder. Attach it to a bug report, together with `ObeliskChamber_crash.txt` or
`ObeliskChamber_freeze.txt` when there is one. `[log] level = debug` writes more, if a developer asks for it. The keys for profiling,
tracing and testing are in [runtime/docs/CONFIG_DEV.md](../runtime/docs/CONFIG_DEV.md).
