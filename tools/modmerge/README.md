# Fateloom

Fateloom is a mod merger for Fire Emblem: Fortune's Weave. It finds where your installed mods clash and merges the data tables
that two or more mods change into one new mod in your mods folder. It also reports where mods' code patches write the same
bytes. Your own mods are never changed.

It works with:
- **Recomps (PC ports):** ObeliskChamber, fefw-recomp and EmblemWeave.
- **Emulator:** Eden's Switch 2 forks. Fortune's Weave is a Switch 2 game, so only Eden's Switch 2 forks run it (Eglantine, Lichii,
  Fortune's Eden, Orchid, Fritchii and others). Ryujinx and the Switch 1 emulators don't.

## For players

1. Open `Fateloom.exe`.
2. Under **Where do you play?**, pick **Emulator**, or open **Recomp** and pick your PC port.
3. Set your mods folder.
   - Eden family: right-click the game, then **Open Mod Data Location**. **Find my mods folder** looks in the usual places.
   - ObeliskChamber: use **Fill from ObeliskChamber.ini**.
   - fefw-recomp and EmblemWeave: use **Fill from fefw.ini**.
4. Set the game's RomFS folder from your own copy of the game. In the Eden family, right-click the game, then **Dump RomFS**.
5. Press **Read mods** and look through the pages:
   - **Data tables** lists every table two mods change. Where two mods change the same row, pick which one wins, or **Keep both**.
     Keep both adds the second mod's row as a new line below the first mod's group of rows.
   - **Code and hooks** lists where code patches and hooks clash.
6. Press **Weave**. Fateloom names the merged mod so that it wins those files over the single mods:

| Where you play | Which mod wins a file | Merged mod | Switching a mod off |
|---|---|---|---|
| Eden family | The first by name | `00-Merged` | The game's Properties, under Add-Ons |
| fefw-recomp, EmblemWeave | The last by name (ignoring case) | `zz-Merged` | Start its folder name with `-` or `_` |
| ObeliskChamber | The first by name, or the last with `[fs] mod_priority = last` | `00-Merged` or `zz-Merged` | `mod.ini` |

Fateloom warns you when a mod's name would sort past the merged mod, since that mod would then win over it.

What merges and what doesn't:
- Tables (`GameData/*.bin`) are compared row by row against the game's own copy. Every row that only one mod changes or adds
  is kept.
- Other files (models, textures, sound) can't be merged. Fateloom says which mod's copy is used.

After you add, remove or switch mods, open Fateloom and weave again. The Overview says when the merged mod is out of date.
ObeliskChamber also checks at every start and leaves out a merged mod that no longer fits.

### Command line

`fateloom-cli` does the same from a terminal. Add `--plays-on yuzu` (Eden family), `--plays-on fefw-recomp` or
`--plays-on emblemweave` when you don't play on ObeliskChamber. The flag sets that program's rules only: the command line
doesn't read the emulator's list of switched-off mods.

```
fateloom-cli merge-folder <game romfs> <mods folder> [--dry-run]   merge every table two or more mods change
fateloom-cli code <mods folder>                                    code patches and hooks, and where they clash
fateloom-cli refresh <game romfs> <mods folder>                    merge again if the mods changed
```

### ObeliskChamber only

- **Code mods (DLLs) that edit tables are merged too.** Set ObeliskChamber.exe in the app, or pass `refresh ... --exe <ObeliskChamber.exe>`,
  and the game starts once without a window to record each DLL's edits. A DLL that edits no table has no part in the merge.
- **`[fs] mod_priority = last`:** the merged mod is named `zz-Merged`. On the command line, add `--last-wins`.
- **The start-up check:** when a mod the merge was made from is gone or switched off, has another copy of a merged file, a mod
  with files was added, or a DLL whose edits it holds is not loaded or was updated, the game leaves the merged mod out for
  that start and says so on screen. A changed settings file of a code mod is only seen when you weave again.

## For mod makers (code mods for the recomps)

Nothing here is required. Fateloom works with any mod. These two optional files are for code mods (`.sites` hooks and DLLs)
made for the recomps; emulators don't load those. `merge_tables` and the capture run are ObeliskChamber's only.

### `hooks.txt`: say what your code does

Put a text file named `hooks.txt` in your mod's folder, beside `mod.ini`. Fateloom shows its lines to players in the code
report, next to each hook, and uses the addresses to find mods that hook the same place.

```
# hooks.txt (optional): what this mod's code does
about = Lets Kai recruit scouts and gives him his own lance

@nsobid DB93B0125F4850601D61C3EDDE012F8EB2ECFE77
0x7101234560 = Adds the scout permission key to the can-recruit check
0x7101234a00 = Raises the support points cap for pairs with Kai
0x710005d170 = Counts play time each frame

@nsobid BDE67CF40E0FE77113188F3AA9D01DD545C6B536
0x7101238880 = Adds the scout permission key to the can-recruit check
```

(The first two addresses of each block are placeholders. `0x710005d170` is one of Obelisk Chamber's own places, the
frame update.)

The format:

| Line | Meaning |
|---|---|
| `about = <text>` | One line on what the mod's code does as a whole. |
| `@nsobid <build ID>` | The lines below are for that game version (the same line as in a `.sites` file). Lines above the first `@nsobid` are for every version. |
| `0x<hex address> = <text>` | What your hook at that address does. One line per hook. The `0x` is required. |
| `# ...` | A comment: a whole line that starts with `#`. Blank lines are fine. |

- List every address your DLL hooks: the sites of your own `.sites` file, and also any place you hook that Obelisk Chamber or
  another mod provides. Those hooks are in no other file, so `hooks.txt` is the only way Fateloom can see them before the
  game runs.
- Write what the hook changes for the player ("Raises the support cap for pairs with Kai"), not how ("midhook, sets w25").
- Without `hooks.txt` Fateloom falls back to the comments in your `.sites` file (the text after `#` on a site's line, or the
  comment lines just above it), and without those it says the mod does not describe the hook.

### `mod.ini`: `merge_tables = off`

A DLL's table edits are normally put into the merged mod, and the game then skips running them. Add this line to your
`mod.ini` when your edits must run in the game at every start instead:

```ini
merge_tables = off
```

Use it when the edit depends on something Fateloom cannot see: the player's save, the date, or rows that a data mod adds.
You do not need it for random values or for edits that build on another DLL's rows: the capture run calls each edit twice
and all of them one after the other, and Fateloom leaves such edits to the game by itself. That also means your
`edit_file` callback is called up to three times for a file in a capture run, so it must not rely on being called once.

## How a merge stays correct

- The merged folder records what it was made from (`merge_inputs.txt`), the picks (`picks.tsv`, each tied to the mod it was
  made against) and the DLL edits it holds (`dll_edits.tsv`).
- Weaving again (or `refresh`) makes it again when a mod is added, removed or switched, a merged file changes, or a code mod's DLL or settings
  change.
- ObeliskChamber checks the record at every start (mods, the merged files' copies, the DLLs) and does not use a merged mod that
  no longer fits.
