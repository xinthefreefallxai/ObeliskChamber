# Building from source

For development. Players should use the zip on the Releases page instead. You need:

- Visual Studio 2022 Build Tools or newer, with "Desktop development with C++" (found with vswhere)
- LLVM 23 or newer (`clang-cl`), in `C:\Program Files\LLVM\bin`, or named by `NX_LLVM` (its bin folder) or `NX_TOOLCHAIN` (a folder with `llvm\bin`)
  Visual Studio 18's C++ library (MSVC 14.52) refuses clang older than 22 with error STL1000; the build scripts and Set up check
  the version first and say so.
- CMake 3.25+, Ninja, Git, [uv](https://docs.astral.sh/uv/) (it fetches Python 3.13), .NET 10 SDK, PowerShell 7 (or Windows PowerShell)
- for the launcher: Rust (stable) and Node.js 20+
- for a release package (`make-release.ps1`): the Vulkan SDK (`VULKAN_SDK` set): its `spirv-cross.exe` and `glslang.exe` go into the
  package for Set up's lighting shader step, and the script stops without them. In a checkout, Set up finds them through `VULKAN_SDK`
  too; without them the step logs that it can't run and the game uses the translated shader.
- NASM 2.14+ (on PATH, or `NX_TOOLCHAIN\bin`, or `-DNXRT_NASM=<nasm.exe>`): the movie decoder's assembly. Without it the runtime still
  builds, but the decoder is C only and 1440p movies fall behind their sound; CMake warns and the log says "C only". A release runtime
  must have it: configure with `-DNXRT_DAV1D_ASM=ON` (a missing NASM then fails the configure), and `make-release.ps1` refuses a
  `fefw_rt.dll` built without it. Install with `winget install NASM.NASM` or `choco install nasm`.
- optional: sccache

## With the launcher

```
git clone <this repository> fefw-recomp
cd fefw-recomp\launcher
npm install
npm run tauri build -- --no-bundle
```

Start `launcher\src-tauri\target\release\ObeliskChamber-launcher.exe`. Built inside a checkout, it works on that checkout: the Setup page lists
which build tools it found and runs, in order, with the log on screen:

1. the Python environment (`tools\.venv`)
2. the game code from your dump: `game\dump\exefs` (the console's `main` is ZBIC-compressed and is written uncompressed)
3. the recompile: lift and compile the six modules into `work\build\fefw` (the long step)
4. the texture transcoder sources (astc-encoder, bc7enc_rdo)
5. `ObeliskChamber.exe` in `game-build\fefw\build\release`
6. the shader translator (our code in `tools\shaders`, derived from Ryujinx's, MIT): builds it
7. the shaders: found in your romfs and translated to SPIR-V in `work\shaders\spirv`
8. `ObeliskChamber.ini` in the run folder (`work\play` unless you choose another)

## By hand, from a clean checkout

From the repository root, in a normal command prompt (the scripts set up the Visual Studio environment themselves):

```
:: 1. Python environment
uv venv tools\.venv --python 3.13
uv pip install --python tools\.venv -r recomp\requirements.txt

:: 2. your dump's ExeFS into game\dump\exefs (main written uncompressed; the dump itself is only read)
tools\.venv\Scripts\python -I tools\nso\prepare_exefs.py --exefs D:\dumps\fefw\updates\131072\exefs

:: 3. lift and compile the six modules into work\build\fefw (NX_JOBS = compile processes, default 20)
recomp\scripts\build_game.cmd fefw

:: 4. texture transcoder sources (optional, recommended), then ObeliskChamber.exe
pwsh -File tools\textures\scripts\fetch_third_party.ps1
pwsh -File game-build\scripts\build_fefw.ps1

:: 5. the shader translator (tools\shaders\translate, derived from Ryujinx's)
dotnet build tools\shaders\harness\SpirvHarness.csproj -c Release

:: 6. the shaders of your romfs, translated to SPIR-V
tools\.venv\Scripts\python -I tools\shaders\ampere\extract_corpus.py --romfs D:\dumps\fefw\updates\131072\romfs ^
    --main game\dump\exefs\main --exefs game\dump\exefs --out work\shaders\corpus --jobs 8
dotnet tools\shaders\build\bin\Release\net10.0\spirv_harness.dll --batch work\shaders\corpus --out work\shaders\spirv --jobs 8
```

Then make a run folder with a `ObeliskChamber.ini` and start `ObeliskChamber.exe` there:

```ini
[log]
path = ObeliskChamber.log
[fs]
exefs = C:/src/fefw-recomp/game/dump/exefs
romfs = D:/dumps/fefw/updates/131072/romfs
save_dir = save
[nvn]
shader_cache = C:/src/fefw-recomp/work/shaders/spirv
bc7_cache = C:/src/fefw-recomp/work/bc7_cache
[dlss]
upscaler = taau
[fefw]
fps60 = 1
output = 1440p
render_ratio = 1.0
```

The toolchain can live anywhere: `NX_LLVM` (clang-cl's folder) for the lift, `NX_LLVM_BIN`, `NX_CMAKE_BIN`, `NX_NINJA_BIN`, `NX_VCVARS`
or one `NX_TOOLCHAIN` folder for the runtime (see `runtime\scripts\env.cmd`), and `-DNXRT_NASM=<nasm.exe>` for NASM.

Runtime tests: `pwsh -File runtime\scripts\build.ps1 -Test`.

FSR 3 in a source build: put AMD's DLLs in `upscalers\fsr` next to `ObeliskChamber.exe` or in the run folder (or name the folder in
`[upscale] fsr_dll`): `amd_fidelityfx_upscaler_vk.dll` and `amd_fidelityfx_loader_vk.dll` from `Kits/FidelityFX/signedbin` of the
[FSR SDK](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK) tag v2.4.0 for upscaling, and `amd_fidelityfx_vk.dll` from
`PrebuiltSignedDLL` of tag v1.1.4 for frame generation. They are never committed, and the release package does not contain them: players add
them themselves ([PLAYING.md](PLAYING.md#fsr-3-any-gpu)).

## Running the Windows package through Proton

The Windows release supports RecompLauncher's `--prepare` and `--play` commands under Proton. The Windows
packager runs `game-build/scripts/prepare_proton.py` with the bundled Zig. This builds the Windows startup objects,
runtime libraries and icon resource in a clean cache before packaging. It needs no dump. Under Wine the bundled
Python uses Zig's Clang and LLD directly to avoid Zig's cache locking failure. The game and any mod DLLs are
still compiled on the player's machine. Native Windows and the Linux packages keep using the usual Zig driver.

To test with `umu-run`, extract the Windows zip to a new directory and run these commands there in Bash.
Set `PROTONPATH` to your installed Proton directory. Keep the same prefix and dump path between runs.

```bash
export PROTONPATH="/path/to/GE-Proton"
export WINEPREFIX="$HOME/.local/share/obelisk-test/pfx" GAMEID=umu-default
dump="/absolute/path/to/updates/131072"  # contains exefs/ and romfs/
launcher="$PWD/ObeliskChamber-launcher.exe"
umu-run "$launcher" --prepare "--game=Z:$dump"
umu-run "$launcher" --play
```

To test the Windows GUI, run `umu-run "$launcher"` without arguments in a fresh prefix. The Windows package
includes `tools/python/provision_webview2.py`. On first use the launcher downloads and verifies the fixed
WebView2 runtime under `%LOCALAPPDATA%\ObeliskChamber\WebView2\<version>`. A second launch with the same
prefix should work offline. Native Windows, explicit runtime overrides and existing registered runtimes skip provisioning.

To test online features in a prefix without `curl.exe` or `tar.exe`, build the Windows test executable with
`cargo test --locked --no-run` in `launcher/src-tauri`. Copy the reported test executable beside the packaged
launcher as `check.exe`. From the extracted package directory, run
`umu-run "$PWD/check.exe" --ignored --exact update::tests::proton_online_services`.
This reads a GameBanana listing and mod details, installs a verified Trinity release in a temporary folder,
and downloads, verifies and unpacks the latest Windows release there. It does not start the game or replace the launcher.

### Updating WebView2 for Proton

The Windows launcher embeds the signed `launcher/src-tauri/webview2.json` as a fallback.
It checks the same file on this project's `master` branch on first setup and once a week on
graphical startup. An approved runtime can reach existing installations without a new launcher release.
The launcher verifies its ECDSA P-256 signature with `launcher/src-tauri/webview2.pub`. The bundled
helper verifies the Microsoft CAB's size and SHA-256 before extraction. Keep the public key stable.

1. Download [Microsoft's fixed x64 runtime](https://developer.microsoft.com/en-us/microsoft-edge/webview2/).
   Test that build under Proton using `WEBVIEW2_BROWSER_EXECUTABLE_FOLDER` with the extracted files.
2. In PowerShell 7.2 or newer on the signing computer, run
   `./game-build/scripts/sign-webview2.ps1 -Cab <tested.cab> -Url <direct-Microsoft-CAB-URL>`.
   The script checks the Microsoft signature and signs the version, URL, size and hash.
   Use the matching URL for that CAB. A version must increase to trigger an upgrade.
3. Run `cargo test --locked webview2` in `launcher/src-tauri` on Windows. Test clean setup, staging from
   an earlier version, a second launch offline and recovery in an isolated prefix. Without the override,
   `state.json` in the WebView2 cache shows the active, pending, previous and failed versions.
4. Publish only the updated signed JSON to `master` for a runtime refresh. For the first rollout, ship
   the launcher and Python helper together. Include the root `recomplauncher.json` in the release so
   RecompLauncher sees `start.opens` set to `game` alongside `--play`.

The signing key is protected by Windows DPAPI for the current user in
`%LOCALAPPDATA%\ObeliskChamberSigning\webview2.dpapi`. Keep it outside the repository and release
packages. Preserve the signing account and its DPAPI recovery material. Losing access requires shipping
a new launcher with a replacement public key. `-Initialize` is only for the first setup of an independent
signing identity and refuses to overwrite existing keys or a feed.

Repeat `--prepare` with the same dump to check that setup reports **Already built**. The launcher writes
`setup.log` beside the executable. This command-line path does not require the Windows launcher window.

## Linux package for Proton

On Linux the game still runs as `ObeliskChamber.exe` through Proton or Wine; the launcher, the first-run build and the shader translator run
natively. `fefw_build.py` builds the same `x86_64-windows-gnu` executable with the Linux build of Zig, and Play starts it through
the launcher's **Runner** setting (empty: Steam's own Proton, else `umu-run`, else `wine`). The launcher writes the `ObeliskChamber.ini` paths as `Z:/...` so they work
under Wine and Proton, also when the game is started from Steam (**Add to Steam** on the Play page adds it as a non-Steam game).
Updating from the launcher works the same way, with the release's `-linux-x64.tar.gz` asset in place of the `-win64.zip`.
The launcher follows this repository's releases (`xinthefreefallxai/ObeliskChamber`). A fork can build one that follows its own: `FEFW_UPDATE_REPO=<owner>/<repo>` at build time, and `FEFW_BUILD_ID=<tag>`
when its release tags are not version numbers (any other latest tag then counts as an update).

The Linux package is made from the Windows one, after `make-release.ps1`, on x86_64 Linux or WSL2:

```
game-build/scripts/make-release-linux.sh work/release/ObeliskChamber-<version>-win64.zip
```

It keeps the runtime (`fefw_rt.dll`, `tools/build/sdk`), the lifter and the rest of the zip, and replaces the launcher (an AppImage
built there), Python (a relocatable CPython from python-build-standalone with the same packages), Zig (same version) and the shader
translator (`dotnet publish -r linux-x64`). It writes `work/release/ObeliskChamber-<version>-linux-x64.tar.gz`.

Build the AppImage on **Ubuntu 22.04 x86-64**. Tauri bundles libraries from the host, including WebKitGTK.
The packager checks the extracted AppImage for dependencies newer than glibc 2.35. Start with a clean
checkout when changing build hosts. This amd64 container base pins Ubuntu 22.04.

```dockerfile
FROM ubuntu:22.04@sha256:9040fa528ca1bf83869d9572c53fa2047335e980ac5606774b369d3363d97591
RUN apt-get update && apt-get install -y build-essential ca-certificates file curl git rsync unzip python3 pkg-config \
    libwebkit2gtk-4.1-dev libxdo-dev libssl-dev libayatana-appindicator3-dev librsvg2-dev
```

Install Node 22 with npm, Rust via rustup and the .NET 10 SDK in that environment. Ubuntu 22.04's default
Node is too old. With WebKitGTK 2.50.4, the launcher opens on Ubuntu 24.04 and Arch Linux under Xvfb.

Other distributions need the equivalent packages. In WSL2 the Windows `PATH` is appended to the Linux one; the script drops those
`/mnt/...` entries, because `linuxdeploy` (the AppImage step) crashes on an unreadable one. Build from a checkout on the Linux
filesystem (`~/fefw-recomp`), not `/mnt/c/...`: it is much faster.

## Native Linux build

### Player package (beta)

Use the Ubuntu 22.04 environment above, Rust 1.89 or newer, Zig 0.17.0 and the packages the runtime
needs: Clang, NASM, Ninja, pkg-config, make and the development headers of FFmpeg, X11 (with Xext, Xrandr,
Xcursor, Xi, Xfixes, Xss and Xtst), XCB, xkbcommon, Wayland, PipeWire, PulseAudio, ALSA, D-Bus and udev.
The two fetch scripts below bring the libvpx and texture sources. Without libvpx the runtime still builds, but
without VP8 and VP9 decoders, and says so only in a note. Ubuntu 22.04's `glslang-tools` provides only `glslangValidator`. Build the lighting tools with
the helper below. It verifies the source archives for glslang 15.1.0 and SPIRV-Cross 1.3.239, then
installs both programs and their licence notices under the chosen prefix. It needs Ninja and CMake
3.27 or newer. The native packager checks the entire package and the extracted AppImage for glibc
requirements above 2.35.

```sh
sudo apt install ninja-build python3-venv xz-utils
python3 -m venv work/cmake-env
work/cmake-env/bin/pip install cmake==3.28.4
PATH="$PWD/work/cmake-env/bin:$PATH" game-build/scripts/build_shader_tools_linux.sh work/shader-tools
export PATH="$PWD/work/shader-tools/bin:$PATH"
runtime/scripts/fetch_libvpx.sh
tools/textures/scripts/fetch_third_party.sh
game-build/scripts/build_fefw_rt.sh --build-dir work/rt --sdk work/sdk
game-build/scripts/make-release-linux.sh --native work/sdk --version <version>
```

The last command builds the native launcher and translator. It bundles them with the static SDK,
Python, Zig and the lifter in `work/release/ObeliskChamber-<version>-linux-native-x64.tar.gz`.
Unpack into a fresh folder. The AppImage uses the same Set up flow from its window and from
`--prepare --game "/path/to/dump"`. Play, `--play` and the Steam shortcut run the generated Linux
executable. Managed launches use `RECOMPLAUNCHER_DATA` for writable files. Standalone beta updates
go into separate folders. See the package README for moving saves between versions.

To test the launcher without a dump, build the front end with `VITE_NATIVE_LINUX=1`, run
`cargo test --locked --features native-linux` in `launcher/src-tauri`, then run
`python3 launcher/tests/native-linux.py /path/to/ObeliskChamber-launcher.AppImage` from the checkout.
The last test runs a temporary package with stand-ins for the build tools and game.

### Developer build

For graphics tests with software rendering, use Mesa 26 or newer. Mesa 26.2.4 passes the two material fade tests
that older versions of lavapipe skip because they can lose Vulkan push constants when switching pipelines.
It skips two pipeline cache tests instead, because it gives no pipelines back to keep.

For an x86_64 Linux build from a checkout, use the repository's `tools/.venv`, the .NET 10 SDK and Zig 0.17.0.
Point `dump` at a decrypted dump with `exefs` and a complete `romfs`. Use a fresh output folder for each update.

```bash
export FEFW_ZIG=/absolute/path/to/zig FEFW_TARGET=linux
dump=/absolute/path/to/dump
game="$PWD/work/game"
tools="$PWD/work/stage/tools"
runtime/scripts/fetch_libvpx.sh
tools/textures/scripts/fetch_third_party.sh
game-build/scripts/build_fefw_rt.sh --build-dir work/rt --sdk work/sdk
game-build/scripts/build_harness_linux.sh work/harness-linux
game-build/scripts/stage_release_linux.sh work/sdk work/stage work/harness-linux
tools/.venv/bin/python -I "$tools/build/fefw_build.py" --exefs "$dump/exefs" --game "$game" --jobs 8
tools/.venv/bin/python -I "$tools/shaders/extract_corpus.py" --romfs "$dump/romfs" --main "$game/exefs/main" \
    --exefs "$game/exefs" --out "$game/corpus" --jobs 8 --progress
"$tools/spirv_harness/spirv_harness" --batch "$game/corpus" --out "$game/shader_cache/spirv" --jobs 8 --no-val
cp -r work/stage/fonts work/stage/locales "$game/"
```

In `$game/ObeliskChamber.ini`, set `[fs] exefs` to the built `$game/exefs`, `romfs` to `$dump/romfs` and
`mods` to `$game/mods` (1.2.0) or `$game/mods-131072` (131072). Set `[nvn] shader_cache` to
`$game/shader_cache/spirv`. Write absolute paths in place of the shell variables. Run `./ObeliskChamber`
from the game folder. To check just the executable, repeat the `fefw_build.py` command with `--check`.

CPU variants: `fma` (what `auto` picks on a processor with FMA3) and `compat` are the portable builds. `znver2` (Steam Deck, Ryzen
3000/4000), `znver3` (Ryzen 5000/6000), `znver4` (Ryzen 7000) and `znver5` (Ryzen 9000) compile the lifted code with `-mcpu=znverN`:
faster, but they run only on that family or newer, and `auto` never picks them. The runtime checks only the FMA build's features at start,
so a family build on an older processor stops at an illegal instruction. The variant is recorded in `build/done.json`; changing `--cpu`
recompiles (the lift is kept).

## Repository layout

| Folder | What |
|---|---|
| `recomp/` | nxrecomp, the AArch64 to C++ lifter (Python), its CMake glue and the per-game config (`recomp/games/fefw`) |
| `runtime/` | the host runtime: kernel and services, NVN2 on Vulkan, audio, input, movies (`runtime/games/ObeliskChamber`: this game's hooks) |
| `game-build/` | builds `ObeliskChamber.exe` from the runtime and the lifted libraries |
| `tools/` | `nso/` (dump preparation), `shaders/` (Ampere shader translator), `textures/` (ASTC to BC7), `tiling/` |
| `launcher/` | the Tauri launcher; `launcher/icon/make_icon.py` draws the app icon |

Generated files stay in `game/` and `work/`, which are git-ignored and must never be committed.

## Contributing

Contributions are welcome: open a pull request against `master`, or an [issue](https://github.com/xinthefreefallxai/ObeliskChamber/issues) first for anything large.

- Keep game files and anything made from them (dumps, extracted assets, decompiled code) out of the repository and out of pull
  requests. Addresses, offsets and hook code are fine.
- Don't copy code from other mods or ports unless its licence allows it; credit what you build on, as the [CREDITS.md](CREDITS.md) do.
- A change to `recomp/games/fefw/builds/<build ID>/main.sites` or to the code converter needs a new **Set up** to take effect; say so in the pull
  request.
- Describe what you tested and on what hardware. Releases get one person's testing on one PC, so a second setup helps.
- Code mods that don't need a change here are best shared on their own (see [Mods](PLAYING.md#mods) and
  [mod_api.h](../runtime/include/nxrt/mod_api.h)).
