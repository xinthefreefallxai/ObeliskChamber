# Player guide

Everything about installing, setting up and playing Obelisk Chamber. The [README](../README.md) has the overview.

**Contents:** [Get started](#get-started) · [Settings](#settings) · [Upscalers](#upscalers) · [Controls](#controls) · [DLC and mods](#dlc-and-mods) · [Help](#help)

## Get started

### Requirements

- Windows 10 or 11, 64-bit
- A 64-bit CPU with SSE4.2 and POPCNT: an Intel Core i3 / i5 / i7 from the first generation (Nehalem, 2008) or newer, or an AMD FX
  (2011) / Ryzen or newer. Set up builds the game for your processor: CPUs with FMA3 (Intel Core from Haswell, 2013, and AMD from
  Piledriver, 2012) get the faster build. Others, such as Sandy Bridge, Ivy Bridge, Xeon E5 v1 / v2, the first AMD FX and Pentium or
  Celeron chips from 2010 on without AVX, get a compatible build that plays the same, a little slower in busy scenes. Older processors (Core 2, AMD Phenom)
  are not supported; Set up and `ObeliskChamber.exe` say so instead of crashing
- A GPU with Vulkan 1.3 and an up-to-date driver. On NVIDIA: 621.47 or newer; for the GTX 900 and 10 series the newest driver NVIDIA
  offers for them
- 16 GB of RAM and about 30 GB of free disk space
- Your own decrypted dump of the game at update **131072** or **1.2.0**, in one of these forms:
  - a folder with `exefs\` and `romfs\`
  - a dump folder with `base\` and `updates\<version>\` (or `patch\`)
  - a [`.nup`](https://github.com/a55uka/nup) package
  - update 1.2.0 dumped as only the files it changed (its `exefs\` has `main` and `main.npdm` but no `sdk`, `subsdk0`-`2` or `rtld`,
    and its `romfs\` only the changed files), together with your complete 131072 dump: Setup finds that dump beside the 1.2.0
    folder or in the launcher's `nup_dump\`, or you choose it under **Base game files**. Its other modules are checked against the
    known 131072 ones, and the 1.2.0 files are laid over its RomFS when the game runs.

  When your files hold both versions, Setup chooses the newest unless you pick the other under **Version**. It reuses game
  code and shaders when they still match. If a switch stops, choose the version again and finish **Set up** before starting
  the game from Steam or the exe.

### Install and play

1. Download `ObeliskChamber-<version>-win64.zip` from the [Releases](https://github.com/xinthefreefallxai/ObeliskChamber/releases) page and extract it to its own folder.
2. Run `ObeliskChamber-launcher.exe`.
3. On **Setup**, choose your dump folder (or **.nup** file) and select **Use these game files**, then **Set up**. The launcher checks your files, builds the game on
   your PC and prepares the shaders. The first setup takes a while; you can **Pause** it and continue later.
4. Press **Play**.

Your saves are in the `save\` folder next to the launcher, and your mods in `mods\`. Those are update 1.2.0's: update 131072
keeps its own in `save-131072\` and `mods-131072\`. The first start of 1.2.0 copies your 131072 saves into `save\` (the
131072 folder is left as it is), and nothing is ever copied back, so each version keeps its own progress from then on. Mods are
not copied: a mod made for one version may not work on the other. The save backups follow the version you set up
(`save-backups\` and `save-backups-131072\`). Coming from 0.4.x, whose `save\` and `mods\` held 131072's files, the launcher
moves them to the `-131072` folders once. Don't go back to a 0.4.x release after that: it would read 1.2.0's saves.

If the first copy fails, the game stops so it can retry on the next launch. Leave the original saves in place.
If you see a save error during play, check free space and write access, pause any sync tool holding the files, and
save again. If the game says a save is still pending, close it and restart after resolving the problem.

### Linux and Steam Deck

Download `ObeliskChamber-<version>-linux-x64.tar.gz` instead, extract it and run `ObeliskChamber-launcher.AppImage`; the steps are the same. The
game runs through Proton: Play needs Steam with a Proton installed, [umu-launcher](https://github.com/Open-Wine-Components/umu-launcher) (`umu-run`) or Wine, or
open **Play > Installation details > Add to Steam** and start it from Steam (also in the Steam Deck's Game Mode). After an update, if the launcher says
Set up has to run again, run it (Desktop Mode on a Deck) before playing from Steam.

#### Windows package through Proton

When using the **Windows** build in RecompLauncher on Linux, choose your own decrypted `.nup` or the folder
that directly contains `exefs/` and `romfs/` (for example, `updates/131072/`). RecompLauncher runs the Windows
launcher's setup and play commands through Proton. Keep the dump accessible in the same location after setup.
Use a separate install folder for each build so their settings, generated files and saves stay separate.

RecompLauncher's setup and play commands skip the launcher window and need no WebView2 download.
After setup, **Play** goes straight to the game for either supported update (131072 or 1.2.0).
If setup reports missing Proton build files, extract the entire updated Windows zip, including `tools/build/proton/`.

To open the **Windows launcher window** on Linux, run `ObeliskChamber-launcher.exe` through Proton without any
arguments. If WebView2 is missing, the launcher downloads Microsoft's x64 runtime (about 417 MiB), verifies it,
then extracts it inside your Proton prefix. Allow 1.5 GiB of free space for the first start. You can cancel
and open the launcher again to retry. Reuse the same prefix to avoid another download.
The Windows package includes the tools for GameBanana, Trinity and launcher updates. You can use these
features without installing Windows `curl.exe` or `tar.exe` in your prefix.

On graphical starts, the Windows launcher checks for a tested WebView2 update at most once a week.
It downloads the runtime from Microsoft in the background. The next start tries the new version
and keeps the previous one for recovery. If the window fails to load after an update, close it
and reopen the launcher to return to the working version. Cached launches work offline.
To stop background checks for both the launcher and WebView2, turn off **Check when the launcher starts**
in **About**. An explicit runtime override is always managed by you.

For offline setup, point `WEBVIEW2_BROWSER_EXECUTABLE_FOLDER` at the Windows path of an extracted
[Microsoft WebView2 Fixed Version x64 runtime](https://developer.microsoft.com/en-us/microsoft-edge/webview2/),
for example `C:\OCWebView2`. That folder should contain `msedgewebview2.exe`. The Linux AppImage above also
provides a graphical launcher without WebView2.

#### The native Linux version (beta)

`ObeliskChamber-<version>-linux-native-x64.tar.gz` is a separate download that runs the game as a Linux program, without Proton
or Wine. It is a first version: if you just want to play, take the Proton package above.

- **You need** a 64-bit PC with glibc 2.35 or newer (Ubuntu 22.04 or later, or a distribution as recent) and a Vulkan 1.3 driver.
- **Use a new folder of its own.** Extract the whole archive there, never over a Windows or Proton install. Run
  `ObeliskChamber-launcher.AppImage`, choose your dump, press **Set up**, then **Play**. If it complains about FUSE, start it with
  `--appimage-extract-and-run`.
- **Your saves** are not shared with the other install. Close both games, set up the same game update here, then open **Play**, press
  **Import saves** under **Manage saves** and choose the other install's `save` folder (1.2.0) or `save-131072` folder (131072). The launcher
  keeps a safety copy of what it replaces.
- **Mods:** file mods, code patches and mods with their own Linux library (`.so`) work. Mods with a Windows DLL, and Trinity Core,
  need the Proton package. Keep the whole mod out of this version's mods folder: Set up, Play and Add to Steam stop while a Windows DLL
  is anywhere in it, even if the mod is switched off.
- **Upscaling:** the launcher offers the built-in one. DLSS, FSR 3, XeSS and frame generation are not in this version.
- **It does not update itself.** Extract a new version into another folder, try it, then import your saves.
- **Add to Steam** makes a Linux shortcut. Leave Steam's compatibility tools off for it.

### Updating to a new release

The launcher checks for new releases when it starts (**About > Check when the launcher starts**). When one is out, an
**Update to ...** entry appears in its menu. It opens **About** with the release notes. If that check is off, open **About** yourself and
press **Check now**. Close the game, then press **Update to ...** there: the launcher downloads the release, checks it against GitHub's
checksum and installs it over the old files (putting the old ones back if anything fails). Then press **Restart launcher**. Your saves,
settings, mods, upscaler files and shader cache are kept. It also tells you whether **Set up** has to run again (only when the new release
changes the game build). If it has to, you can play again when Set up has finished, so plan some time for it.

This works the same with the Linux package for Proton. The launcher of 0.5.1 needs a very new Linux system (its files ask for glibc 2.43).
If it does not start on yours, download `linux-x64` of the new release and [update by hand](#updating-by-hand).

If you use RecompLauncher, update there. Launchers before 0.2.2 (and the original fefw-recomp's) look for updates in the original's
repository, so update those by hand once; a launcher run from a source checkout says so
and is updated with git.

### Updating by hand

If **Settings** names a **Run folder**, clear it first so the new launcher uses the new folder. Close the game and launcher.
Keep the old folder intact as a backup and extract the new package into a fresh folder. If your game files are in the
old folder’s `nup_dump`, import the `.nup` again or keep the old folder in place.
Copy `ObeliskChamber.ini`, `controls.ini`, and any `upscalers`, `sdmc` and `mods-removed` folders. Include hidden files.

- **From 0.5 or later**, copy `save`, `save-backups` and `mods` for 1.2.0, and `save-131072`, `save-backups-131072` and
  `mods-131072` for 131072, whichever exist. Copy **`save.layout`, `save-backups.layout` and `mods.layout`** beside them.
  If a `.layout` file is missing and you have only the plain folder (no `-131072` folder beside it), open and close
  the new launcher once before copying that plain folder. This creates its marker.
- **From 0.4.x or earlier**, copy the plain `save`, `save-backups` and `mods` folders before starting the launcher.
  It moves them to the 131072 folders once. If you used a test build with `-1.2.0` folders, bring those too.
- If you changed `save_dir` or `sd_card_dir`, check those paths in the copied ini. The save marker sits beside the actual
  save folder and uses its name, for example `MySaves.layout`.

Check your dump path or import the package again. Choose **Version** if offered, press **Use these game files**, then
**Set up**. Run **Set up** again after copying any code mods and when you first return to the other game version. In a fresh folder the
shaders are translated again, so Set up takes about as long as the first time.

### Unpacking another .nup

The launcher unpacks a `.nup` package into `nup_dump` in its folder, and uses that again when you choose the same package. If you choose
another one, it is unpacked beside the old files and then takes their place. The old files stay in `nup_dump.old` (the next time in
`nup_dump.old.1`, and so on), so there must be room for both. The files of update 131072 take about 30 GB.

The launcher never deletes these copies. Setup names what is only in the old folder, for example add-ons or another game version. Delete an
old folder only when the game runs with the new files and you need nothing that is only in the old one.

## Settings

### Where the settings are

In the launcher, open **Settings** and pick a category from the left list or the selector at the top of smaller windows.
Use **Display** for window mode and output resolution, **Graphics** for render scale and upscaling, and **Performance**
for gameplay speed and the frame rate limit. Choose **Unlimited** to remove the limit. Press **F1** for the selected
setting's full explanation and **Ctrl+S** to save. Change the run folder separately under **Launcher > Advanced settings**.

Press **F1** in game for
the overlay, or open **+ > System > Recomp Options**. [docs/SETTINGS_GUIDE.md](SETTINGS_GUIDE.md) lists the settings worth
changing, what each does and who gains from changing it (slower GPUs, small CPUs, Intel, ultrawide, HDR). Every option is described in
[runtime/docs/CONFIG.md](../runtime/docs/CONFIG.md).

### Game language

**Settings > Language** (or **F1 > Game**) picks the language of the game's text and voices: Japanese, English (US or UK), French,
German, Italian, Spanish, Korean and Chinese (Simplified or Traditional). *Automatic*, the default, follows your Windows display
language and uses English when the game has no translation for it. The change applies the next time the game starts.

## Upscalers

### DLSS (NVIDIA RTX only)

NVIDIA's files cannot be shipped here, so DLSS stays off until you add them. Take them from NVIDIA's
[Streamline SDK](https://github.com/NVIDIAGameWorks/Streamline) (v2.x, the `bin/x64` folder of the release, not the development one) and
put these four files in a folder named `upscalers\streamline` next to `ObeliskChamber-launcher.exe`:

```
sl.interposer.dll   sl.common.dll   sl.dlss.dll   nvngx_dlss.dll
```

Then choose **DLSS** (or **Automatic**, which picks DLSS when the files and an RTX GPU are there) as the Upscaler in **Settings**, and
restart the game. `ObeliskChamber.log` says `Streamline ... started` and `DLSS (Streamline)` when it works. The folder can be somewhere else:
set it under **Settings > Graphics > Advanced settings > DLSS (Streamline) folder**.

For DLSS frame generation (RTX 40 or newer, with Windows' hardware-accelerated GPU scheduling on) add five more files from the same
folder: `sl.dlss_g.dll`, `sl.reflex.dll`, `sl.pcl.dll`, `nvngx_dlssg.dll` and `NvLowLatencyVk.dll`.

On an RTX 30 or older GPU, NVIDIA's own files refuse frame generation. Some community mods replace some of these files to run it on
older GPUs. We don't ship or support them. If you use one, put its files in the same `upscalers\streamline` folder, replacing the
originals as the mod says, and set `frame_gen_any_gpu = 1` under `[dlss]` in `ObeliskChamber.ini` in the run folder (or the environment
variable `NXRT_DLSS_FRAME_GEN_ANY_GPU=1`). The game then no longer turns frame generation off just because Streamline says the GPU
is too old, and the mod's own answer decides. `ObeliskChamber.log` shows the outcome on its `framegen` and `dlss` lines.

### FSR 3 (any GPU)

FSR 3 needs AMD's signed FidelityFX files, which you download from AMD's
[FidelityFX SDK](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK) repository. Put them in `upscalers\fsr` next to
`ObeliskChamber-launcher.exe` (create the folder):

```
amd_fidelityfx_upscaler_vk.dll   amd_fidelityfx_loader_vk.dll   FSR 3 upscaling (Kits/FidelityFX/signedbin of tag v2.4.0)
amd_fidelityfx_vk.dll                                            FSR 3 frame generation (PrebuiltSignedDLL of tag v1.1.4)
```

Choose **AMD FSR 3 upscaling** as the Upscaler and/or **AMD FSR 3 frame generation** under **Settings > Frame rate**, then restart
the game. Frame generation adds one generated frame between two real ones; the HUD and text are taken from the real frames, so they
stay sharp. It works best with VSync off on a 120 Hz or faster display: with VSync on the game renders at most half the refresh
rate, and on a display slower than twice the game's frame rate generation pauses. **Settings > Graphics > Advanced settings > FSR 3 (AMD) folder** shows
whether the files are found, and can point to another folder. If a file is missing, `ObeliskChamber.log` names it and the game carries on with TAAU (or without frame generation).

### XeSS (any GPU, best on Intel Arc)

XeSS needs Intel's `libxess.dll`, which you download from `bin/` of the [XeSS SDK 3.0.2](https://github.com/intel/xess/releases/tag/v3.0.2)
release. Put it in `upscalers\xess` next to `ObeliskChamber-launcher.exe` (create the folder). It also needs the
[Microsoft Visual C++ 2015-2022 Redistributable (x64)](https://aka.ms/vs/17/release/vc_redist.x64.exe). Then choose **Intel XeSS** as the
Upscaler in **Settings** and restart the game. If the file or the runtime is missing, `ObeliskChamber.log` says so and the game uses TAAU.

## Controls

### Keyboard and controller

Any controller works, and so does the keyboard, with no setup. The button prompts in the game follow the one you used last: press a
key and they show keys, touch the controller and they show its buttons. The keyboard drives the Switch buttons the game knows:

| Keys | Switch | |
|---|---|---|
| W A S D | Left stick | Move |
| Arrow keys, I J K L | Right stick | Camera |
| Enter, Space | A | Confirm |
| Esc, Backspace | B | Back |
| R | X | |
| F | Y | |
| Q / E | L / R | E: dash in town |
| Z / C | ZL / ZR | C: map in town |
| Tab | + | Menu |
| M | - | |
| 1 2 3 4, or numpad 8 2 4 6 | D-pad up, down, left, right | |
| V / B | Left / right stick click | |

The movement keys push the stick all the way. **F1** (settings), **F2** (frame rate counter), **F12** (screenshot, saved in the
`screenshots` folder next to the game) and **Alt+Enter** (full screen) are the runtime's own keys. **F1 > Controls** lists the keys as they are now. To leave the game cleanly, use **Quit game** at the
bottom of the F1 menu (click it twice), **Quit Game** under **+ > System**, or close the window (**Alt+F4**): each saves the settings
and ends the game normally.

<details>
<summary><b>Changing keys</b></summary>

To change a key, close the game and edit `[bindings.all]` in `controls.ini` in the run folder (the game creates it on its first
start). Each line is `key = action`:

```
[bindings.all]
W = move_forward
Return = btn_a
G = btn_x
X = none
```

Left side: a key name (`Return`, `Space`, `Left Shift`, `Up`, `Keypad 8` ...). Right side: `move_*`, `look_*`, `dpad_*`, `btn_a`,
`btn_b`, `btn_x`, `btn_y`, `btn_l`, `btn_r`, `btn_zl`, `btn_zr`, `btn_plus`, `btn_minus`, `btn_lstick`, `btn_rstick`, or `none` to
switch a key off. An older `controls.ini` gets the keys above added at the next start (only keys you have not bound yourself; the
old file is kept as `controls.ini.bak`). To go back to the default keys, delete the `[bindings.*]` sections. Controller options (stick dead zones,
button mapping, prompts) are under **Settings** and **F1 > Controls**.

If the game cannot read a line, it skips that line, says so on screen and keeps your file as `controls.ini.bad`.
The launcher also keeps a broken `launcher.json` as `launcher.json.bad`. Both use `.bad2` through `.bad9` for different copies.
If all nine copies differ from the damaged file, move a copy somewhere safe to make room before saving again.

</details>

### Mouse

The game has its own mouse controls, made for the Switch 2's Joy-Con 2 used as a mouse, and the PC mouse drives them. Move the mouse
or click and the game switches to its mouse controls (its prompts show mouse buttons); press a key or touch the controller and it
switches straight back. Whichever you used last is in control.

- **Bases, dungeons:** the mouse turns the camera, left click talks, opens and attacks, right click cancels or opens the menu, the
  wheel zooms the camera while standing still. Walk with WASD or the stick.
- **Battle maps:** the mouse moves the map cursor (faster when you move it faster), left click selects and confirms, right click
  cancels.
- **Menus:** moving the mouse up or down moves the selection, left click confirms, right click goes back.

While the game is in its mouse controls the Windows pointer is hidden and kept in the window (it comes back where the game's pointer
was). A key, the controller, **Alt+Tab** or **F1** frees it. The game's own **System > Mouse Controls** page shows every button, and
its **System > Settings** set the speeds: the rows marked (Mouse) on the General, Battle and Bases/Dungeons tabs (camera
sensitivity, map cursor speed, menu cursor speed), and **Method for Switching to Mouse**, which should stay automatic. Leave the
game's angle calibration alone (a desk mouse needs none; **Reset Calibration** undoes it). **F1 > Controls > Mouse** has the PC side:
mouse controls automatic, always or off, and the mouse speed before the game's own (`[mouse] jc2_speed` in `controls.ini`).

On battle maps, hold **Y** (keyboard **F**) to move the cursor faster with the stick or keys.

## DLC and mods

### DLC

DLC is used when you dump it from your own copy, like the game. Put each add-on in `dlc\<title id>\romfs` of your dump folder (next
to `exefs\` and `romfs\`, or next to `base\` and `updates\`). A `.nup` with add-ons is unpacked that way on its own. The **Play**
page lists the DLC it found.

### Mods

#### RomFS mods

RomFS mods go in the `mods\` folder next to the launcher (**Play > Installation details > Open mods folder**), in the layout emulators use:
`mods\<mod name>\romfs\...`. Files in a mod replace the game's files at the same path. If two mods change the same file, the mod
whose name sorts first wins (as on Eden), so you can name them `01-...` and `02-...`. Rename a mod to start with `-` or `_` to turn it off.

#### Code patches (exefs)

Code mods (exefs patches) go in `mods\<mod name>\exefs\` or a folder inside it: an `.ips` / `.ips32` file named after main's
build ID (`BDE67CF40E0FE77113188F3AA9D01DD545C6B536.ips` for 1.2.0, `DB93B0125F4850601D61C3EDDE012F8EB2ECFE77.ips` for 131072)
or a `.pchtxt` with that `@nsobid`; patches for the other code files (`sdk`, `subsdk0`-`2`, `rtld`) work too. Because the game code is
compiled ahead of time, they are applied when the game is built, not when it starts: after adding, changing or removing one, press
**Set up** again (the Play page says the build is out of date). Patches are read as Eden reads them, so a mod made for Eden works
as it does there; a mod made for fefw-recomp or EmblemWeave may need the line `patch_rules = recomp` in its `mod.ini` (Set up's
note says when). If Set up cannot apply a mod’s code patches, it leaves those patches out. The mod’s files and DLL
still load if enabled. Open **Mods** to see why the patches were left out. To disable the entire mod, turn off both
**Files** and **Code**. Each game version reads its own mods folder (`mods\` for 1.2.0, `mods-131072\` for 131072), so
install a mod in each folder you play. A patch may also add code in the padding right after main's code or rodata (a "code cave", up
to the next 4 KiB page): Set up then grows that segment so the code is built in. Details for mod makers: [MODDING.md](MODDING.md).
When a mod's hook and a code patch need the same instruction, the hook wins. To use the patch, turn off the hook mod's ExeFS
part or move the mod out of the mods folder, then run **Set up**. Run **Set up** again if you turn the hook back on.
For a whole `exefs/main` replacement, move the conflicting hook mod out of the mods folder and choose **Set up → Rebuild the game code**.
Removing a mod that only adds hook sites (`.sites`) normally needs just a restart. If a mod blocked verification of Tessera scene
hooks, move its folder out of the mods folder and run **Set up** to check the remaining sites. Switching it off can leave its sites in the build.

#### DLL mods

Code mods made for this port can also be DLLs in the mod's `exefs\` folder (`mods\<mod name>\exefs\<mod>.dll`), so one mod folder can
carry an emulator's patches and this port's DLL side by side. They load when the game starts and can hook the game at the sites it was
built with. A DLL mod that needs hook sites of its own lists them in a `.sites` file beside it (see
[mod_api.h](../runtime/include/nxrt/mod_api.h)); like exefs patches, they are added when the game is built, so press **Set up** after
installing or updating such a mod (switching it on or off normally needs only a restart unless it conflicts with a patch). A mod whose sites
the current build lacks is named on screen at start and marked "needs Set up" in the menu. When a `.sites` file has a mistake, Set up
leaves that mod's hook sites out and goes on; the **Mods** page shows the reason, and only a corrected version of the mod helps. From interface version 2 a mod can also give the game functions of its own to call, which is what adding an entry to one
of the game's menus needs, and from version 3 a mod can change the game's data files as they are loaded (add rows to a table,
for example), so two mods that add to the same file no longer overwrite each other. From version 4 a mod can show a list screen in the game's own style, with a value per row that left and right change. A DLL runs with the same rights as the game: only install mods you trust. `[fs] dll_mods = false` in `ObeliskChamber.ini` turns them
off. Writing one: [runtime/include/nxrt/mod_api.h](../runtime/include/nxrt/mod_api.h), and [MODDING.md](MODDING.md) for how mods
work here and their limits.

#### Installing over a mod

When the **Mods** page installs a mod over one you have (an update, or another mod with the same folder name), it says so first. The old
one is moved to the `mods-removed\` folder next to the launcher, not deleted: delete it there when you no longer need it.

#### Switching mods on and off

Mods can be switched on and off in the game: the title screen's DLC entry reads **DLC / Mods** and lists every mod folder on a RomFS
tab and an ExeFS tab. The switch is the file `mod.ini` in the mod's folder (`romfs = on` / `off`, `exefs = on` / `off`; no file means
on), which you can also edit by hand. RomFS files and DLLs follow it at the next start, exefs patches at the next **Set up**.

## Help

### Troubleshooting

- **"These game files are a different version"**: updates 131072 and 1.2.0 are supported. Check that you dumped the update, not only
  the base game.
- **"These game files hold only what the update changed"**: a 1.2.0 dump of only the changed files needs your 131072 dump too.
  Choose its folder under **Base game files** on the Setup page.
- **"ObeliskChamber.exe was built from the game code of update ..."** at start: the game files the launcher points at are another
  version than the one Set up built. Press **Set up** again.
- **Setup stopped or failed**: press **Set up** again to continue where it stopped. **Open full log** on the Setup page shows what
  went wrong. The game you had before is not damaged, but after an update, a mod change or a change of the game version you can only play
  again when Set up has finished.
- **A mod file is locked by another program**: if that happens during Set up, the mod is left out, and the launcher asks for Set up again
  once the file is free. If it happens while the launcher checks the game, **Play** says that Setup is not finished. Close the other
  program and open the **Play** page again; a restart is not needed. Files that are just open in an editor are normally fine.
- **The game closes or freezes**: look at `ObeliskChamber.log` in the launcher's folder, and update your GPU driver.
- **Intel GPU, crash at or after the title screen**: the log should have a `GPU quirks: [gfx] intel_compat on` line. If you copied
  `ObeliskChamber.ini` from a test build, remove the lines you added to its `[nvn]` and `[gfx]` sections: a key set by hand wins
  over the Intel defaults.
- **A short black flash, blocky clouds or slow texture pop-in after loading** in an older build: update; 0.3.0 fixes these.

### Reporting problems

Open an [issue](https://github.com/xinthefreefallxai/ObeliskChamber/issues) with `ObeliskChamber.log`, your GPU, driver and Windows version, and the release you used. Please do not attach
game files or anything made from them.
