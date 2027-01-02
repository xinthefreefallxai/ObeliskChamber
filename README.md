# Obelisk Chamber

<a href="https://recomplauncher.com/game/obeliskchamber"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="48"></picture></a>

**Fire Emblem: Fortune's Weave, rebuilt to run natively on your PC.**

Play at up to 120 fps, at any resolution and on any screen shape, with DLSS, FSR 3 or XeSS, HDR, mods, and keyboard and mouse or
any controller. This isn't an emulator: the game's own code is rebuilt into a real PC program, on your PC, from your own copy of
the game.

**[Download](https://github.com/xinthefreefallxai/ObeliskChamber/releases/latest)** ·
[What's new](https://github.com/xinthefreefallxai/ObeliskChamber/tree/master/docs/releases) ·
[Player guide](https://github.com/xinthefreefallxai/ObeliskChamber/blob/master/docs/PLAYING.md)

> **Built on [fefw-recomp](https://github.com/Goldoire/fefw-recomp) by Goldoire,** who made this port. Most of the code here is
> still Goldoire's, and everything Obelisk Chamber adds stands on that work. Thank you, Goldoire.

## Features

### Smooth and sharp
- **[3D Renderer](docs/SETTINGS_GUIDE.md#3d-renderer-and-glow)** defaults to **Game**. **Tessera** is our experimental 3D renderer for updates 131072 and 1.2.0.
  Choose it under **Graphics** in the launcher or in the game and restart. **F1 > Graphics > Live render state** shows which renderer drew the scene.
  If the picture goes black or play becomes unstable, choose **Game** in the launcher and restart.
- **60 or 120 fps**, at any resolution and render scale, with dynamic resolution if you want it.
- **DLSS, FSR 3 and XeSS** upscaling, and **DLSS or FSR 3 frame generation**.
- **HDR**, including the game's own HDR picture.
- **Graphics presets from Low to Ultra**, one for handheld PCs, plus fine control over shadows, reflections, ambient occlusion, crowds and scenery, and
  the console's Docked or Handheld quality.
- **Shaders built ahead of time** and textures streamed in the background, for smooth play and short loads.

### Made for your screen
- **Ultrawide (21:9, 32:9 and wider):** a wider view of the world, with menus and the HUD centred and talk portraits widened to fit.
- Windowed, borderless or fullscreen.

### Play your way
- **Keyboard and mouse** through the game's own mouse controls (made for the Switch 2's mouse mode), with keys you can remap.
- **Any controller**, with button prompts that match the one in your hands, and DualSense haptics (wired).
- **5.1 surround** or stereo, and volume up to 200%. As an option, 3D sounds can come from their own direction on 5.1 and Atmos
  speakers.
- Every language the game ships with, your DLC, and the game's photos saved to a folder.
- **Update 1.2.0 or 131072:** set up either one, or both and switch between them. Each keeps its own saves and mods.

### Settings and saves inside the game
- **Recomp Options** in the game's own **System** menu, styled like the game, or the **F1** overlay. Most settings change while
  you play.
- **Save slots:** keep several playthroughs side by side, name them, and save or load any slot in one press from the menu.

### Mods
- **A mod manager in the launcher:** install mods from a file or folder, set which one wins, switch parts on or off, and browse
  GameBanana if you turn it on.
- **A Mods menu on the title screen** to switch mods on and off in game.
- **Works with emulator mods** the way Eden reads them: RomFS mods in the usual folder layout, `.ips` / `.pchtxt` code patches,
  mods made for Eden's code layout, and an SD card folder.
- **Code mods as DLLs**, which can add their own menus and panels in the game.

### A launcher that does the work
- **Point it at your dump and press Set up.** It checks your files, builds the game for your processor and prepares the shaders.
  Nothing else to install on Windows.
- **Updates itself** when installed from GitHub, keeping your saves, settings and mods (RecompLauncher keeps its installs up to
  date itself).
- **Styled after the game's menus,** and fully usable with a controller.
- **Linux and Steam Deck** through Proton, with **Add to Steam** for Game Mode (the Steam Deck fixes are new and still being
  tested). A first **[native Linux version](docs/PLAYING.md#the-native-linux-version-beta)**, which needs no Proton, is a separate beta download.

## Get started

**You need:**
- Windows 10 or 11 (64-bit), or Linux / Steam Deck
- A 64-bit processor with SSE4.2 and POPCNT: an Intel Core from 2008 on, or an AMD FX or Ryzen
  ([details](https://github.com/xinthefreefallxai/ObeliskChamber/blob/master/docs/PLAYING.md#requirements))
- A graphics card with Vulkan 1.3 and an up-to-date driver. On NVIDIA: 621.47 or newer; for the GTX 900 and 10 series the
  newest driver NVIDIA offers for them
- 16 GB of RAM and about 30 GB of free disk space
- Your own decrypted dump of the game at update **131072** or **1.2.0** (a folder or a `.nup` file; an update dumped as only the
  files it changed works together with your 131072 dump)
- On Linux: Steam with Proton, umu-launcher or Wine to run the game (the native Linux beta needs none of them)

**With RecompLauncher:** open
[Obelisk Chamber on RecompLauncher](https://recomplauncher.com/game/obeliskchamber), install it, pick your dump, and play.
RecompLauncher builds the game for you the first time.

**From GitHub:**
1. Download the latest release's Windows `win64.zip` (or, for Linux, `linux-x64.tar.gz`) from
   [Releases](https://github.com/xinthefreefallxai/ObeliskChamber/releases/latest) and extract it to its own folder.
2. Run `ObeliskChamber-launcher.exe` (on Linux, `ObeliskChamber-launcher.AppImage`).
3. On **Setup**, choose your dump and press **Set up**. The first build takes a while; you can pause it and carry on later.
4. Press **Play**.

DLSS, FSR 3 and XeSS need files from NVIDIA, AMD or Intel that we don't include. The
[player guide](https://github.com/xinthefreefallxai/ObeliskChamber/blob/master/docs/PLAYING.md#upscalers) shows where to get them
and where they go.

> **The game is not included, and you can't download it here.** You need your own legally dumped copy. Everything that reads it
> happens on your PC. See [LEGAL.md](https://github.com/xinthefreefallxai/ObeliskChamber/blob/master/LEGAL.md). Not affiliated
> with or endorsed by Nintendo or Intelligent Systems.

## Help

The [player guide](https://github.com/xinthefreefallxai/ObeliskChamber/blob/master/docs/PLAYING.md) covers settings, controls,
upscalers, mods and troubleshooting. Something wrong? Open an [issue](https://github.com/xinthefreefallxai/ObeliskChamber/issues)
with your `ObeliskChamber.log`, your graphics card and driver, and the release you used. Please don't attach game files.

## Credits

**[Goldoire](https://github.com/Goldoire)** made [fefw-recomp](https://github.com/Goldoire/fefw-recomp), the port this project is
built on. It brought the game to PC natively, with its frame rate, resolution, upscaling, ultrawide and control options and the
launcher that sets it all up. With the last release, Goldoire wrote that anyone is free to continue the work, and Obelisk Chamber
does that.

Thanks also to fefw-recomp's contributors (Stellarznith, Aidan Kinzett, Paulius (Kompas9), Abubakar-ux and rushodian-jpg), and
to [Stephen Jayakar's](https://github.com/stephenjayakar/fefw-recomp) and [Paulius's](https://github.com/Kompas9/fefw-recomp) forks
for their speed-ups and fixes. Contributors to Obelisk Chamber include ranbinrang-rgb and Mi-Kel, and metrist38's fefw-recomp lent
the mod manager and Steam Deck fixes. The port is built with [nxrecomp](https://github.com/drakolordx7/nxrecomp) by drakolordx7 and
started from pokopia-recomp, among the many ports, mods and libraries it learns from. The full credits, licences and who wrote what
are in
[CREDITS.md](https://github.com/xinthefreefallxai/ObeliskChamber/blob/master/docs/CREDITS.md).

## For developers

[Building from source](https://github.com/xinthefreefallxai/ObeliskChamber/blob/master/docs/BUILDING.md) ·
[Everything Obelisk Chamber changes, in detail](https://github.com/xinthefreefallxai/ObeliskChamber/blob/master/docs/FEATURES.md) ·
[Every setting](https://github.com/xinthefreefallxai/ObeliskChamber/blob/master/runtime/docs/CONFIG.md) ·
[Testing](https://github.com/xinthefreefallxai/ObeliskChamber/blob/master/docs/TESTING.md) ·
[Contributing](https://github.com/xinthefreefallxai/ObeliskChamber/blob/master/docs/BUILDING.md#contributing)

## License

GPL-3.0 ([LICENSE](https://github.com/xinthefreefallxai/ObeliskChamber/blob/master/LICENSE)). Third-party code keeps its own licence.
