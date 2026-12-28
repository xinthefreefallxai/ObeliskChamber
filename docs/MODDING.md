# Making mods for Obelisk Chamber

This guide is for people who make mods for Fire Emblem: Fortune's Weave and want them to work in Obelisk Chamber. It covers
data mods, code patches and code mods (DLLs): where they go, how the game loads them, what a code mod can do, and the limits.
Players who only want to install mods need [PLAYING.md](PLAYING.md#mods).

Two versions of the game are supported: update **1.2.0** (main build ID `BDE67CF40E0FE77113188F3AA9D01DD545C6B536`) and update
**131072** (main build ID `DB93B0125F4850601D61C3EDDE012F8EB2ECFE77`). See [Two game versions](#two-game-versions).

**New in 0.5.0 for mod makers:**
- Update 1.2.0 beside 131072, each with its own mods folder: `mods` for 1.2.0, `mods-131072` for 131072 ([2](#2-mod-folders)).
- Code patches are read as Eden reads them, with a `mod.ini` line for mods made for fefw-recomp or EmblemWeave
  ([4](#4-code-patches-ips-and-pchtxt)).
- `romfslite/`, `romfs_ext/` (`.stub` and `.ips`) and mods for DLC files ([3](#3-data-mods-romfs)).
- Patches for `sdk`, `subsdk0`..`subsdk2` and `rtld`, initial values in `.bss`, whole replaced code files, and mod code that
  jumps from one code file into another as on Eden ([4](#4-code-patches-ips-and-pchtxt)).
- Mod code reached through an edited pointer or a built address is compiled, and code Set up can't find runs in an interpreter
  instead of stopping the game ([4](#4-code-patches-ips-and-pchtxt)).
- An SD card folder for mods that save files there ([10](#10-settings-that-affect-mods), `[fs] sd_card`).

## Contents
1. [How Obelisk Chamber runs the game](#1-how-obelisk-chamber-runs-the-game)
2. [Mod folders](#2-mod-folders)
3. [Data mods (RomFS)](#3-data-mods-romfs)
4. [Code patches (IPS and pchtxt)](#4-code-patches-ips-and-pchtxt)
5. [Code mods (DLLs)](#5-code-mods-dlls)
6. [Hook sites](#6-hook-sites)
7. [Recipes](#7-recipes)
8. [Testing and troubleshooting](#8-testing-and-troubleshooting)
9. [What mods can't do yet](#9-what-mods-cant-do-yet)
10. [Settings that affect mods](#10-settings-that-affect-mods)

## 1. How Obelisk Chamber runs the game

Obelisk Chamber is not an emulator. The game's ARM64 code is translated to C++ ahead of time and compiled into
`ObeliskChamber.exe` on the player's PC when they press **Set up** in the launcher. A runtime (`fefw_rt.dll`) provides the
console's system services and turns the game's graphics into Vulkan.

What that means for mods:
- **Code patches are applied by Set up, not when the game starts.** After a player adds, changes or removes a code patch, Set up
  has to run again. The launcher tells them when.
- **Data mods and DLL code mods need no rebuild.** They are read at each start.
- **Guest memory is at the same addresses as on the console.** A game pointer can be used directly from a DLL. The modules sit
  at fixed addresses, the same on both game versions:

  | Module | Address |
  |---|---|
  | `main` (the game) | `0x7100000000` |
  | `sdk` | `0x7500000000` |
  | `subsdk0`, `subsdk1`, `subsdk2` | `0x7600000000`, `0x7640000000`, `0x7680000000` |
  | `rtld` | `0x7700000000` |

- **Each game function is a C function** named `f_<address>` that takes a `Ctx*`, which holds the guest registers: `x[0..30]`,
  `x[31]` (SP), `v[0..31]` (128-bit vector registers), TPIDR and so on. See `recomp/include/nxrecomp/ctx.h`. The condition flags
  are *not* kept in the `Ctx` (see [The flags rule](#the-flags-rule)).

Mods made for Eden and the other yuzu-family emulators, and for the fefw-recomp and EmblemWeave PC ports, are meant to work
here unchanged. The DLL interface is shared with those two ports, so a code mod can target all three.

### Two game versions

The player's dump decides the version; with both, Set up asks which to build. What differs for mods:
- **Main's code moved in 1.2.0.** Most functions are unchanged but sit at other addresses, and some of the game's objects grew.
  An address, offset or byte check written for one version is wrong on the other.
- **Each version has its own mods folder** ([2](#2-mod-folders)). Mods are never copied between them, so players install a mod
  once for each version they play.
- **Code patches and sites are matched by build ID.** One mod folder can carry a patch for each version side by side
  (`DB93B012....ips` and `BDE67CF4....ips`, or two `.pchtxt` files with different `@nsobid-` lines, or two `.sites` files); the
  one for the other version is skipped. A patch for only one version simply does nothing on the other.
- **The other code files didn't change.** Update 1.2.0 brings a new `main` only; a dump of just the files 1.2.0 changed is used
  with the player's 131072 `sdk`, `subsdk0`..`subsdk2` and `rtld`. Patches for those files carry their own build IDs, so the same
  one applies on both versions.
- **Data files:** 1.2.0 changed about 3,000 RomFS files. Data mods are laid over the version's own files, so a replacement file
  made from 131072's copy can undo 1.2.0's changes to it. `romfs_ext/` patches and `edit_file` edits apply to the file as it is
  on that version.
- **DLLs** load on both versions. There is no build ID in `NxModApi`: check a few bytes at known addresses in `nxmod_init` (and
  `nxmod_early` for file edits, [5.2](#52-start-up)) and pick that version's addresses, or decline.
- **1.2.0's add-on content** isn't out yet and isn't supported yet.

## 2. Mod folders

Mods go in the `mods` folder next to the launcher for update 1.2.0, or `mods-131072` for update 131072 (the launcher's
**Open mods folder** opens the one for the version set up). They use the layout emulators use:

```
mods/
  My Mod/
    romfs/        data files, laid over the game's
    romfslite/    more data files, under this mod's romfs/ (Atmosphere and Eden read it too)
    romfs_ext/    <path>.stub removes a game file or folder, <path>.ips patches a game file (as on Eden)
    exefs/        code patches (.ips, .ips32, .pchtxt), hook sites (.sites), code mods (.dll)
    mod.ini       optional: which parts are on, and how its code patches are read
```

Below, `mods/` means the folder for the version being played. Coming from 0.4.x, whose `mods` folder held 131072's mods, the
launcher moves that folder to `mods-131072` once (an existing `mods-131072` is left alone, and nothing is deleted).

- Any folder up to four levels below `mods/` that holds `romfs/`, `romfslite/`, `romfs_ext/` or `exefs/` is a mod. So `mods/<name>/`,
  `mods/contents/<title id>/<name>/` and pack folders such as `mods/My Pack/<name>/` all work. A mod's own subfolders are not
  searched for more mods.
- A folder named after another game's 16-digit title ID is skipped. A folder named after one of this game's DLC data IDs holds mods
  for that DLC (see [3](#3-data-mods-romfs)).
- Code patches may sit in subfolders of `exefs/`. `.sites` and `.dll` files must be directly in `exefs/`.
- One mod can have all the kinds at once, for example an emulator patch and an Obelisk Chamber DLL side by side.

### Switching mods on and off
- A folder whose name starts with `-` or `_` is off. One that starts with `.` is hidden.
- A mod's `mod.ini` can switch each part off without renaming anything, so the folder stays usable on an emulator:
  ```ini
  romfs = on
  exefs = off
  ```
  `on`/`off`, `1`/`0`, `true`/`false` and `yes`/`no` all work. A missing file or line means on. The title screen's
  **DLC / Mods** menu and the launcher's **Mods** page write this file; they change only these two lines and keep the rest (such as
  `patch_rules`, [4](#4-code-patches-ips-and-pchtxt)). When the launcher installs a new version of a mod, the player's two
  switches stay and the new version's other lines replace the old ones (a `patch_rules` line stays when the new version's
  `mod.ini` has none).

When a change takes effect:

| Change | Takes effect |
|---|---|
| Data files, DLLs, switching those on or off | Next start |
| Adding, changing or removing a code patch, switching a patch mod's `exefs` on or off, renaming or reordering a patch mod | After Set up |
| Adding a `.sites` file or a new site to one | After Set up |
| Removing a `.sites` mod or site | Next start unless it blocked a code patch or verification of Tessera scene hooks. Run Set up in either case. |
| Switching a `.sites` mod off | Next start unless a hook blocked a code patch. Run Set up to apply that patch, and again if you restore the hook. A disabled mod can still block Tessera. Move its folder out of the mods folder and run Set up to clear that conflict. |

### Load order
- **Data files:** when two mods have the same file, the mod whose name sorts first by name bytes wins, as on Eden (a mod in a title ID folder, `mods/contents/<title id>/X`, sorts by its own name `X`, as in Eden's `load/<title id>/X`). Upper
  case comes before lower case (`A` before `a`). Players can control the order with prefixes such as `01-`, `02-`. The
  launcher's Mods page shows clashes and can reorder mods for the player, which renames the folders to `NN-name`.
- **Code patches:** applied in name order ignoring case, and where two mods write the same bytes the later one wins.
- **DLLs:** loaded in name order ignoring case. Several DLLs in one mod load in file-name order.

## 3. Data mods (RomFS)

- Files in `romfs/` are laid over the game's files. A file at the same path replaces the game's; a new path is added.
- File and folder names match the game's ignoring ASCII case.
- Two mods that change the same file are not merged: one file wins (see [Load order](#load-order)). If your mod adds rows to a
  shared table, consider a DLL with `edit_file` instead ([5.4](#54-the-api-by-version)): several mods can edit the same file in
  turn, each seeing the previous result.
- `romfslite/` is a second data folder, laid under the same mod's `romfs/`: where both have a file, `romfs/` wins.
- `romfs_ext/` changes files instead of replacing them, as on Eden. `romfs_ext/Data/x.bin.stub` (any content) takes
  `Data/x.bin` out of the game's files, and `romfs_ext/Data.stub` takes the whole `Data` folder out, also files other mods add
  there. `romfs_ext/Data/x.bin.ips` patches `Data/x.bin` as the data mods left it, with an IPS or IPS32 patch whose offsets count
  from the start of that file. As on Eden, a patch with a record past the end of the file, a cut-off record or no end marker is
  not applied at all (the game log says why), an RLE record is cut at the end of the file, and nothing makes a file longer.
  A stub from any mod counts; where two mods have an `.ips` for the same file, the mod that would win a clash (see
  [Load order](#load-order)) is used. A code mod's `edit_file` sees the file after the `.ips`. Files over 256 MiB are not
  patched. `[fs] romfs_ext = false` leaves both folders out.
- **DLC files:** as on Eden, a mod in a folder named after a DLC's data ID (`mods/<data id>/<name>/romfs`, or under
  `mods/contents/<data id>/`) is laid over that DLC's files; `romfslite/` and `romfs_ext/` work there too. The game's own mods
  don't change DLC files, and a DLC mod's `exefs/` is not used. Code mods' `edit_file` does not see DLC files.
  `[fs] dlc_mods = false` serves DLC files as dumped.
- Reads of low memory that nothing is mapped at return 0 and writes there are dropped, as on the emulators. Some emulator mods
  rely on this without knowing it (for example a table that keeps a stale offset).

## 4. Code patches (IPS and pchtxt)

Patches go in `exefs/`, as for an emulator.

- **Patches are matched by build ID, as on Eden.** An `.ips` or `.ips32` file counts when its file name, up to the first dot,
  is the build ID of one of the game's code files: `main` (`BDE67CF40E0FE77113188F3AA9D01DD545C6B536.ips` on 1.2.0,
  `DB93B0125F4850601D61C3EDDE012F8EB2ECFE77.ips` on 131072, optionally followed by zeros up to 64 digits; `<id>.v2.ips` counts
  too), `sdk`, `subsdk0`..`subsdk2` or `rtld`. A `.pchtxt` counts when its last
  `@nsobid-` line matches one of them. Patches for other game versions are skipped. Everything below applies to each file, with
  that file's own offsets; code caves and `.bss` values work in every file. Mods read with `patch_rules = recomp` (below) patch
  `main` only, as fefw-recomp and EmblemWeave do. Some `sdk` functions are replaced by Obelisk Chamber's own code (graphics,
  DLSS, some locks), so a patch there is built in but has no effect. `[mods] module_patches = false` uses `main`'s patches only,
  as before.
- **Whole files** (`exefs/main`, `exefs/sdk`, `exefs/subsdk0`..`subsdk2`, `exefs/rtld`, as on Eden's LayeredExeFS): when two
  mods ship the same file, the first mod by name wins (as Eden sorts them), and IPS / pchtxt patches apply on top. Obelisk Chamber is built for
  the game's own code, so a whole file is used only when it is the same build as the game's (same build ID): Set up applies the
  bytes it changes as patches of that mod, checked like any patch. A file of another build, or a code file the game doesn't have
  (`subsdk3`..`subsdk9`, as exlaunch plugins use), leaves the mod out with a note; so does a file that can't be read. A longer
  segment counts as the file's own bytes, and other patches may write over it. A file whose data and `.bss` end past the game's
  makes that file's image longer, and one with a smaller `.bss` makes it shorter, as on Eden (Set up sizes the `.bss` first); with
  `[mods] cross_file_jumps` the code files after it then sit where Eden would put them.
  `main.npdm` is not read. Mods read with `patch_rules = recomp` don't use whole files. With `[mods] module_patches = false`
  a mod that ships a whole `sdk`, `subsdk*` or `rtld` is left out. `[mods] layered_exefs = false` ignores whole files.
- **Code that spans files, as on an emulator:** Eden loads the code files back to back (rtld, main, subsdk0..2, sdk), so a mod
  made on it can branch, or build an address with ADR / ADRP, from its code in one file into code it put in another (the padding
  after another file's code, or that file's data). Obelisk Chamber gives each file its own place in memory, so Set up reads such a
  jump as Eden would place the files and the translator sends it to the right place here; code a mod put in a file's data is
  translated too, when a branch from mod code reaches it (from that branch to its first `B`, `BR` or `RET`). Code reached only
  through a register (`BR` / `BLR` to an address the mod computes, a table of routines, a stored pointer) is not translated; when
  the game gets there it runs it in an interpreter, slower but as an emulator would (`[mods] interp_fallback`). Absolute pointers stored in data are not moved (they
  would not survive Eden's own address choice either). The layout is Eden's on PC; mods tuned on Android Eden with NCE, or with
  program arguments set, may assume other distances. `[mods] cross_file_jumps = false` turns this off.
- **Offsets:** IPS offsets count from the start of the NSO file, so the code starts at `0x100`. pchtxt addresses are read the
  same way: a pchtxt written in memory offsets needs `@flag offset_shift 0x100`.
- **pchtxt syntax** (IPSwitch), read as Eden reads it: `@nsobid-<id>`, `@flag offset_shift`, `@enabled` / `@disabled` blocks,
  `@stop`, `@little-endian` / `@big-endian` (accepted, but bytes are written as typed), values as `"strings"`, `'strings'` or hex.
  - `@flag offset_shift` is a C number: `0x100` is hex, `100` is decimal, `0100` octal. Write the `0x`.
  - A value written in spaced groups (`1F 20 03 D5`) writes only its last group, as on Eden. Write bytes without spaces.
  - Lines before the first `@enabled` / `@disabled` are not applied.
  - Inside a block every line is a patch, so a title there whose first word and last group read as hex (`Add Money 50`) writes
    bytes (here `50` at `0xADD`), as on Eden. Put titles above the block's `@enabled` or after `//`.
  - A lone `/` or a `#` starts a comment; in strings `\n`, `\t` and the like are control codes and any other escaped character is
    itself.

  Set up prints a note wherever one of these rules changes what a line does, and the game's log repeats it at each start.
- **A mod made for fefw-recomp or EmblemWeave:** put this line in the mod's `mod.ini` and its patches are read their way (groups
  joined, lines before a block applied, `offset_shift` always hex, the build ID of an `.ips` name ending at its last dot, and a
  record outside main leaves the mod out):
  ```ini
  patch_rules = recomp
  ```
  `patch_rules = emulator` reads the mod as the emulators do even when the player set `[mods] patch_rules = recomp` for every mod. Nothing in a pchtxt or IPS file says which reader it was made for, so the line is the mod's way to say
  it. When Set up reads a mod the Eden way and finds lines Eden reads differently, its note suggests this line. Ship it in your
  mod's folder; emulators ignore `mod.ini`. Patches are built into the game by Set up, so after adding or changing the line run
  **Set up** again (the launcher asks for it, as for any changed patch).
- **Initial values in `.bss`:** a patch may write into main's `.bss`, the zeroed memory after the data segment (up to the end
  of the image, rounded to 4 KiB). As on Eden, those bytes then start with the patch's values instead of zero. Set up builds them
  into the data segment. Mods read with `patch_rules = recomp` can't do this (the mod is left out, as before);
  `[mods] bss_patches = false` turns it off for every mod.
- **Code caves:** a patch may write into the padding after main's code or read-only data, up to the next 4 KiB page. Set up grows
  the segment so the new code is compiled in. Two mods can't use the same padding.
- **Finding your code:** new code in main's code segment (a cave after it, or the zero padding between the game's functions) is
  compiled when your patch leads to it: a `B` or `BL`; a pointer in main pointing at it (for example a virtual function or callback
  pointer you edited); an `ADR`, or an `ADRP` followed within 8 instructions by an `ADD` of the same register, that makes its
  address; or an `LDR` of an 8-byte literal holding its address or its offset in main (`ldr x16, =target` then `br x16`). For the
  last two the address must start your code or follow a `ret`, `br` or `b`. Code reached only another way (an `ADRP` + `LDR`, an
  address computed at run time) is not compiled, and calling it stops the game with "indirect call to an address that is not a known
  function". The padding after read-only data is for data only: code there is never compiled.

As on Eden, bytes a patch writes below offset `0x100` are not written; past the end of main (its data and zeroed memory, to
the page) a pchtxt record is skipped or cut, and an `.ips` file with a record that reaches past it is not applied. Set up and
the game's log note each case. Malformed lines (a title line in a block, odd-length hex) are passed over or refused rather than
written as Eden would.

A mod is **left out whole**, with a note in Set up's output and the game's log, when one of its patches:
- touches an instruction Obelisk Chamber hooks (any site in `recomp/games/fefw/builds/<build ID>/main.sites` for the game's build, or one another mod adds),
- writes inside a code file but outside its code, read-only data, data or cave padding (for example into its zeroed memory),
- writes cave padding another mod already wrote,
- or can't be read or parsed.

A mod with patches for several files (`main` and `sdk`, say) is left out of all of them when one is left out. The other mods
still apply. The game's log says at each start which mods' patches are in the build.

Functions your patch touches are translated in a simpler way that doesn't assume the usual calling convention, so hand-written
patch code behaves as on an emulator.

## 5. Code mods (DLLs)

A code mod is a 64-bit Windows DLL in a mod's `exefs/` folder. It runs native code with the game's full rights, can hook the
game's functions, call them, read and write its memory, edit its data files and add settings panels.

The interface is a plain C table. Build with Clang (including clang-cl) or MinGW GCC, as C11 or C++: the headers use GCC/Clang
extensions that MSVC's `cl.exe` does not accept. Add `runtime/include` and `recomp/include` to the include path and include
`<nxrt/mod_api.h>`. The header is the reference: it documents every member.

### 5.1 A minimal mod

```c
#include <string.h>
#include <nxrt/mod_api.h>

static const NxModApi* g_api;

static void on_frame(Ctx* c, void* user) {
    /* once per frame, on the game's main thread */
}

__declspec(dllexport) int nxmod_init(const NxModApi* api, const char* mod_dir) {
    if (!api->game_id || strcmp(api->game_id, "fefw") != 0) return 1;   /* not Fortune's Weave: decline */
    /* check a few bytes at known addresses here, and return 1 if the game build is not the one you expect */
    g_api = api;
    api->log(api, 2, "hello from my mod");
    api->on_frame(on_frame, 0);
    return 0;   /* 0 = started */
}
```

### 5.2 Start-up

```c
__declspec(dllexport) int nxmod_init(const NxModApi* api, const char* mod_dir);   /* required */
__declspec(dllexport) int nxmod_early(const NxModApi* api, const char* mod_dir);  /* optional */
```

In C++, put `extern "C"` in front of both.

1. When the game starts, every DLL is loaded. A DLL next to yours in the same folder is found if yours depends on it. A DLL
   without `nxmod_init` is unloaded.
2. **`nxmod_early`** (optional) runs right after loading, before the game's files are set up and before the game is in memory.
   Use it to register file edits. Only `log`, `edit_file`, the version 3 helpers and `get_interface` may be called here.
3. The game's files are set up, with every registered edit applied.
4. **`nxmod_init`** runs once, at the game's first frame, on the main thread. The game's code is in memory, so this is the place to
   check you have the right build (for example by reading a few bytes at known addresses) and to register hooks.

Returning nonzero from either function **declines** the mod: its hooks, frame callbacks, panels and pending file edits are
removed, and functions it gave the game return 0. A mod declined in `nxmod_early` never gets `nxmod_init`. File edits already
applied when `nxmod_init` declines stay for that run, so **a mod that edits data checks the game version in `nxmod_early`**.

Each mod gets its own copy of the `NxModApi` table, so `log` can name it.

### 5.3 Versions
The table only grows. Check `api->version` against the version you need, and `api->size` before reading a later member. The
current version is **7**.

For a mod that also runs on fefw-recomp and EmblemWeave, use versions 1 to 3 plus panels, and ask for anything newer by name
with `get_interface` ([5.5](#55-named-interfaces)).

### 5.4 The API by version

| Version | Member | What it does |
|---|---|---|
| 1 | `version`, `size`, `game_id` (`"fefw"`), `main_base` | Identity |
| 1 | `log(api, level, text)` | A line in the game's log naming your mod. Levels: 0 error, 1 warning, 2 info, 3 debug (not written at the default log level) |
| 1 | `hook_inline`, `hook_mid`, `hook_entry(addr, fn, user)`, `hook_remove(id)` | Hooks at hook sites ([6](#6-hook-sites)). Return an id, 0 on failure |
| 1 | `call_guest(c, addr, args, nargs)` | Call a game function with `x0..x7` = `args` (the rest of `x0..x7` are 0); returns `x0`. Only from a hook or `on_frame`, with the `Ctx` it was given. The call runs on the stack 0x100 bytes below `c`'s SP, and every register of `c` is restored afterwards. The function must return normally (a C++ exception escaping it is not caught) |
| 1 | `is_mapped(addr, size)`, `is_function(addr)` | Check memory before touching it, or an address before calling it |
| 1 | `on_frame(fn, user)` | Called once per frame on the main thread, with its `Ctx` |
| 2 | `make_function(fn, user)` | Returns a game address that runs your function, for a vtable slot or callback. Arguments in `c->x[0..7]`, result in `c->x[0]`. A limited number per run |
| 2 | `make_writable(addr, size)` | Makes the game's read-only data (vtables, constants) writable |
| 3 | `edit_file(path, fn, user)` | Edit a game data file as the files are set up: you get its bytes (the game's, or a data mod's replacement, after earlier editors) and may `replace()` them. Only from `nxmod_early`. `.zst` files arrive compressed. Files over 256 MiB are not offered; missing files are not created |
| 3 | `mod_count()`, `mod_folder(i)` | The installed mods' folders, in load order |
| 3 | `read_file`, `write_file(path, ...)` | Files on the PC, UTF-8 paths. Writes go through a temporary file |
| 3 | `zstd_decompress`, `zstd_compress` | For the game's `.zst` data |
| 3 | `alloc`, `free_mem` | Memory for mods built without a C runtime |
| 4 | `open_list(c, item, list)` | Opens a list screen in the game's own style from a game menu item's confirm handler: up to 3 tabs, a label, value and help line per row, callbacks for left/right/confirm/back. Your confirm callback answers 3 to close the list or 13 to keep it open and redraw; the menu item's own handler then answers the game 9 ("opened a screen") |
| 5 | `add_panel(title, fn, user)`, `panel_visible()` | A settings panel in the Mods window (F8) and the in-game menu's Mods tab, drawn with `NxModUi` widgets: text, checkbox, sliders, button, separator, tree, tooltip |
| 6 | `get_interface(api, name, version)` | Named interface tables ([5.5](#55-named-interfaces)) |
| 7 | `notice(api, level, text)` | A short message on screen that goes away by itself (top right). Levels as `log`, plus 4 for success; 0 (error) shows 8 s and goes first, the others 3 to 6 s. Any thread. Up to 512 bytes and 4 lines; at most 8 waiting per mod. The same as EmblemWeave's and Trinity's version 7 |

`open_list` and `add_panel` share one slot in the table. The runtime tells them apart by the first argument, so panels written for
EmblemWeave work here too.

**Panels run on the thread that draws frames, not the game's main thread**, while the game keeps running. A panel may read game
memory and change your mod's own variables, but must not call `call_guest` or change game state. Set a flag and do the work in
`on_frame`.

### 5.5 Named interfaces
From version 6, a mod asks for features by name with `get_interface(api, name, version)` instead of guessing from the version
number. Rules are in `runtime/docs/MOD_INTERFACES.md`; in short:
- Names are ASCII, case-sensitive, `<owner>.<name>`, using `a-z`, `0-9` and `-`, at most 127 bytes.
- A table starts with `uint32_t size, version` and only grows. Version 0 means "any". An unknown name returns NULL: treat that as
  "not available here", not as an error.
- Lookups work from any thread, including `nxmod_early`; tables stay valid for the whole run.

Obelisk Chamber answers:

| Name | Version | What |
|---|---|---|
| `nxp.nxmod` | 1 | The `NxModApi` table itself |
| `obeliskchamber.list` | 1 | `open_list` (the list screen), as `NxModListApi`. NULL on the other ports |
| `nxp.host` | 1 | Which runtime this is (`obelisk-chamber`), its versions, what it offers, and the language the game runs in (`en-US`, `ja-JP`, ...) |
| `nxp.notice` | 1 | The same on-screen messages as `notice`, for plugins built on Trinity |
| `nxp.input` | 1 | Take the player's input for your own screen (`hold` / `release`; the game gets none meanwhile), and read the pad and keyboard |
| `nxp.capture` | 1 | Save the next frame shown as a PNG; returns an id you can ask the status of. Offered from the first frame on, not in `nxmod_early` |
| `nxp.render` | 1 | Set contrast, saturation, black level and gamma for the whole picture while your mod wants them; clearing gives the player's own settings back. Exposure, shadows and highlights are refused here |
| `nxp.graphics` | 1 | Read the output size, SDR or HDR, the upscaler, whether frame generation is on, and recent frame times |

The `nxp.*` tables' layouts are Trinity's (`include/nxp/nxp.h`); details in `runtime/docs/MOD_INTERFACES.md`.

`nxp.ui`, `nxp.settings`, `nxp.files` and `nxp.frame` are names shared between the PC ports of this game. Obelisk Chamber does
not answer them itself; Trinity, a plugin layer that runs on all of these ports, provides them on top of `nxp.nxmod`.

## 6. Hook sites

A **site** is an instruction in main where the compiled game calls into the runtime, so hooks can run there. You can only hook an
address that is a site: a hook registered anywhere else never runs (the log warns, and the launcher shows it).

Obelisk Chamber's own sites are in `recomp/games/fefw/builds/<build ID>/main.sites` (one folder per supported build of main), with comments saying what each one is for. A mod that needs
other places adds its own sites.

### 6.1 The three kinds

| Kind | Hook signature | Runs | Return |
|---|---|---|---|
| `inline` | `void fn(Ctx* c, uint64_t addr, void* user)` | Before the instruction at `addr` | Nothing. Every inline hook at the site runs |
| `midhook` | `int fn(Ctx* c, uint64_t addr, void* user)` | Before the instruction at `addr` (not a function's first instruction: use `entryhook` there) | 0 = carry on; nonzero = "handled": the function returns at once |
| `entryhook` | `int fn(Ctx* c, uint64_t addr, void* user)` | At a function's first instruction | 0 = run the function; nonzero = the hook replaced the whole function |

- A hook that returns "handled" must leave the registers as a return from that function would: the result in `x0`, SP and the
  callee-saved registers as they were.
- A midhook can also run the rest of the function itself with `call_guest(c, <site address>, ...)` and then return nonzero, to do
  work after it. Pass `c->x[0..7]` as the arguments. Because `call_guest` runs the call on a lower stack and restores every
  register afterwards, this only works where the rest of the function does not use its stack frame and only its `x0` result
  matters. Read [the flags rule](#the-flags-rule) too.
- Several hooks can share a site and run in registration order. For midhooks and entry hooks, the first one that returns
  nonzero ends the chain.
- A site costs a call every time that instruction runs, even with nothing attached. Avoid sites in very hot loops.

### 6.2 Adding your own sites
List them in `exefs/<any name>.sites` beside your DLL:

```
@nsobid DB93B0125F4850601D61C3EDDE012F8EB2ECFE77
midhook   0x7100e1d03c      # what it is for
entryhook 0x7101234560      # (placeholder address)
```

- Only `inline`, `midhook` and `entryhook`, in lower case. Other kinds are skipped with a warning.
- The `@nsobid` line is required and takes a space, unlike the `@nsobid-` of a pchtxt. Files for another build are skipped, so a
  mod for both versions ships one `.sites` file for each, with that version's addresses (the example above is for 131072).
- Addresses are absolute guest addresses in main, in hex, on an instruction (a multiple of 4).
- A file without `@nsobid`, or (in a file for this version) a line that isn't `<kind> <hex address>` or an address outside main's
  code, leaves out all of your mod's sites: Set up goes on, with a note naming the file and line, and the launcher's Mods page
  shows the reason. The rest of the mod is still used, so your DLL loads but its hooks don't run.
- Tell players that Set up must run after installing or updating your mod. The launcher shows "Needs a build", and if they start
  the game without it, your mod is named on screen and marked "needs Set up" in the game's Mods menu.

### The flags rule
The condition flags (NZCV) live inside each compiled function, not in the `Ctx`. So `c->N`, `c->Z`, `c->C` and `c->V` are
meaningless in a hook: never read or set them.

This only matters for a midhook that runs the rest of the function itself (`call_guest` at its own site), because that copy
starts with stale flags. Put such a site where the flags are set again before anything reads them:
- right after a `bl` / `blr` call, or
- at a `cmp`, `tst`, `subs`, `adds`, `ands` or `fcmp` (not `ccmp` / `fccmp`, which read them).

Never between a compare and the `b.cond`, `csel`, `cset` or `ccmp` that uses it. Set up prints a note when one of your midhooks
breaks this rule. Inline hooks, and midhooks that return 0 or return "handled" without running the rest, are safe anywhere.

### Registers in hooks and callbacks
- Integer and pointer arguments are in `c->x[0..7]`; float and vector arguments and results are in `c->v[...]`, as in the AAPCS64.
- Inside a site hook every register in `c` is the function's current value.
- A `make_function` callback or `on_frame` sees correct arguments, but not its caller's callee-saved registers (`x19..x28`): don't
  read those from `c` there.

### Functions you can't hook at their start
For speed, some of the game's hottest functions run as native code (the `inline_replace` list in `recomp/games/fefw/config.py`).
- A function a mod hooks (a site of any kind anywhere in it) or patches keeps the game's own code, so the mod works as usual. The
  same goes for a function that one of the native ones does the work of itself (`native_absorbs` in the same file).
- One gap: main's zstd decompression (`ZSTD_decompressMultiFrame`) runs as native code with everything it calls, so a hook on one of
  zstd's inner functions runs only when that one falls back. Hook the outer function instead.
- That costs every player of your mod the speed-up for that function, even while your hook does nothing. Check the list before
  choosing a site, and pick another place when you can.
- Obelisk Chamber's own sites don't do this.

## 7. Recipes

- **Replace a game function:** an `entryhook` site in your `.sites`, then `hook_entry`. Do the work, set `c->x[0]`, return 1.
  To wrap the function instead, do your work and return 0.
- **Change a value mid-function:** an `inline` site, then change the register in `c` (for example `c->v[1]` before a clamp).
- **Skip the rest of a function:** a `midhook` that sets `c->x[0]` and returns 1. Running the rest yourself with `call_guest`
  has limits ([6.1](#61-the-three-kinds)) and [the flags rule](#the-flags-rule).
- **Redirect a virtual call without any site:**
  1. `make_writable` on the vtable;
  2. `make_function(my_fn, user)`;
  3. write the returned address into the slot;
  4. call the original from `my_fn` with `call_guest` if you need it.

  The same approach adds entries to the game's own menus.
- **Per-frame logic:** `on_frame`, reading and writing game objects directly (check addresses with `is_mapped`).
- **Data changes that combine with other mods:** `edit_file` from `nxmod_early`. Each editor sees the previous one's result.
- **A settings UI:** `add_panel` for the F8 window and the menu's Mods tab, or an `open_list` screen from a hooked menu item for
  an options page in the game's style.
- **Your own files:** build paths from `mod_dir` and use `read_file` / `write_file`. To find files other mods ship, walk
  `mod_folder(i)`.

Obelisk Chamber's own game features use the same mechanisms, and their source is a set of worked examples:
`runtime/games/ObeliskChamber/` (for example `ObeliskChamber_camera.cpp` for inline hooks that change registers, `ObeliskChamber_frame.cpp` for
entry hooks and midhooks, `ObeliskChamber_saveslot.cpp` for vtable slots). They are built into the runtime, so they call the game
directly rather than through `NxModApi`.

## 8. Testing and troubleshooting

- **The log:** `ObeliskChamber.log` next to the launcher. Lines tagged `mods` show your `log` lines and each DLL loading, starting with its
  hook count, declining, missing sites, file edits (`<mod>: <path> edited (a -> b bytes)`) and data-file clashes
  (`romfs: <path> is in two mods: <folder> is used`). Set up's notes about code patches are in its output and in the log.
- **The launcher's Mods page** shows, after each run, what happened to each DLL: started (with its hooks), declined (with your
  return code), hooks at places this build lacks, or a load error:

  | Code | Meaning |
  |---|---|
  | 126 | A DLL it needs is missing, often the Microsoft Visual C++ Redistributable (x64) |
  | 127 | A DLL it uses lacks a function it needs |
  | 193 | Not a 64-bit Windows DLL |

  The same data is written to `ObeliskChamber_mods.json` next to the launcher.
- **Crashes:** when the game stops inside your DLL's code, the launcher names your mod and suggests switching it off.
- **Version checks:** test `api->version` and `api->size` for every member past version 1, and decline cleanly on a game version
  you don't support.
- **Ruling mods out:** `[fs] dll_mods = false` in `ObeliskChamber.ini` loads no DLLs.

## 9. What mods can't do yet

- **Graphics:** a mod can set the picture controls (`nxp.render`) and save a frame (`nxp.capture`), but can't read the depth
  buffer or add its own pass.
- **Audio:** no interface. Input: `nxp.input` lends the player's input and reads pad and keyboard, but has no mouse movement.
- **Other modules:** hook sites work only in main. Code patches work in `sdk`, `subsdk0`..`subsdk2` and `rtld` too
  ([4](#4-code-patches-ips-and-pchtxt)), but new code files (`subsdk3`..`subsdk9`, as exlaunch plugins use) are not loaded.
- **Cheats:** emulator cheat files (`cheats/` folders) are not read.
- **Mods on the SD card:** mods go in `mods/`; `sdmc/atmosphere/contents` is not searched.
- **Hot reload:** DLLs load once per start; sites and patches need Set up.
- **Threads:** a mod may create its own threads, but may call game functions only on the thread and `Ctx` a hook or `on_frame`
  gives it.
- **`make_function`:** a limited number per run.
- **Merging data files:** two data mods with the same file are not merged; use `edit_file`.

## 10. Settings that affect mods

These go in `ObeliskChamber.ini`. The defaults suit almost every mod.

| Setting | Default | What it does |
|---|---|---|
| `[fs] mods` | `mods` | The mods folder for data mods and DLLs. The launcher sets it to `mods` for update 1.2.0 and `mods-131072` for update 131072. Set up always uses that folder next to the launcher, so code patches and sites in a folder set here by hand are not applied |
| `[fs] mod_priority` | `first` | Which data mod wins a clash: the one sorting first by name bytes, as on Eden. `last`: the one sorting last ignoring case |
| `[fs] mod_name_case` | `ignore` | Being tested. `exact` matches file names exactly, as Eden does (a wrongly cased folder then becomes a separate folder the game never opens) |
| `[fs] dll_mods` | `true` | Load code mods |
| `[fs] dlc_mods` | `true` | Lay mods in a DLC's data ID folder over that DLC's files, as Eden does (see [3](#3-data-mods-romfs)). `false`: DLC files as dumped |
| `[fs] romfs_ext` | `true` | Read mods' `romfslite/` and `romfs_ext/` folders as Eden does (see [3](#3-data-mods-romfs)). `false`: leave them out |
| `[fs] mod_status` | `true` | Write `ObeliskChamber_mods.json` for the launcher's Mods page |
| `[fs] sd_card` | `true` | The game has an SD card: the folder `[fs] sd_card_dir` (default `sdmc` in the game folder), as Eden's `sdmc` folder. A mod that mounts the SD card (nn::fs::MountSdCard) reads and writes files there; to keep files a mod saved on Eden, copy that mod's own folder from Eden's `sdmc` into it (mods themselves still go in `mods/`, not `sdmc/atmosphere`). `false`: no SD card |
| `[mods] bss_patches` | `true` | Patches that write main's `.bss` give it initial values, as on Eden (see [4](#4-code-patches-ips-and-pchtxt)). Read by Set up |
| `[mods] module_patches` | `true` | Patches for `sdk`, `subsdk0`..`subsdk2` and `rtld` (by their build IDs) are applied as for `main`, as on Eden (see [4](#4-code-patches-ips-and-pchtxt)). Read by Set up |
| `[mods] layered_exefs` | `true` | Whole `main` / `sdk` / `subsdk*` / `rtld` files in a mod's `exefs/` are used when they are the same build as the game's (see [4](#4-code-patches-ips-and-pchtxt)). Read by Set up |
| `[mods] cross_file_jumps` | `true` | Jumps in mod code from one code file into another are read as Eden lays the files out, and mod code in a file's data is translated (see [4](#4-code-patches-ips-and-pchtxt)). Read by Set up |
| `[mods] interp_fallback` | `true` | Mod code that Set up did not translate (reached by a computed jump, a table of routines, a return address a mod builds itself) runs in an interpreter instead of stopping the game; the log names each such address once (`[interp]`) |
| `[mods] patch_rules` | `emulator` | How code patches are read: as Eden (see [4](#4-code-patches-ips-and-pchtxt)). `recomp`: as fefw-recomp and EmblemWeave. A mod's own `mod.ini` line `patch_rules = ...` wins for that mod. Read by Set up |
| `[mods] exefs_order` | `ignore_case` | Being tested. Order of code patches: by name ignoring case. `case_sensitive`: by name bytes, as Eden. Read by Set up |
| `[fefw] mod_menu` | `true` | The title screen's **DLC / Mods** menu |
| `[gfx] mods_key` | `F8` | Key for the Mods window. Until a mod adds a panel, the key goes to the game and to mods that poll it |
| `[memory] unmapped_access` | `zero` | Reads of unmapped low memory return 0 and writes are dropped, as on the emulators. `crash` crashes as on the console |
| `[memory] unmapped_reserve_mb` | `64` | Keeps the lowest MiB free of the PC's own allocations, so stale offsets read 0 |
| `[memory] unmapped_eden` | `false` | Being tested. Answers unmapped accesses at every address, as Eden does |

Every key is described in full in `runtime/docs/config/mods.md` (the "Mods and mod compatibility" topic of `runtime/docs/CONFIG.md`).
