# Fateloom

Fateloom is a standalone mod merger for Obelisk Chamber (the crate is `obelisk-modmerge`, the program `fateloom`). It finds where installed mods clash, merges data tables that two or more mods
change into one mod folder, and reports what every code mod hooks. It never changes a mod: the result is a new folder,
`00-Merged`, in the mods folder.

## For players

```
fateloom merge-folder <game dump romfs> <mods folder>      merge every table two or more mods change
fateloom code <mods folder>                                code mods: hooks, patches, clashes
fateloom refresh <game dump romfs> <mods folder>           make the merge again if the mods changed
```

- Tables (`GameData/*.bin`) are compared row by row against the game's own copy. Rows only one mod changes or adds are all
  kept. Where two mods change the same row, the mod that would win anyway keeps it unless you pick (`--pick <row>=a|b|both`;
  `both` keeps the second mod's row as a new line below the first mod's group of rows).
- Other files (models, textures, sound) cannot be merged: the report says which mod's copy is used.
- Code mods (DLLs) that edit tables are merged too. `refresh ... --exe <ObeliskChamber.exe>` starts the game once without a
  window to record each DLL's edits (also the first time after a `merge-folder`). A DLL that edits no table has no part in
  the merge.
- With `[fs] mod_priority = last` in the game's settings, add `--last-wins`: the merged mod is then named `zz-Merged`.
- After changing mods, run `refresh`. If you forget, the game checks at each start: when a mod the merge was made from is
  gone, switched off or has another copy of a merged file, a mod with files was added, or a DLL whose edits it holds is not
  loaded or was updated, the merged mod is left out for that start and the game says so on screen. A changed settings file
  of a code mod is only seen by `refresh`.

## For mod makers

Nothing here is required. Fateloom works with any mod. Two optional files make its report say more about your mod.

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
- `refresh` makes it again when a mod is added, removed or switched, a merged file changes, or a code mod's DLL or settings
  change.
- The game checks the record at every start (mods, the merged files' copies, the DLLs) and does not use a merged mod that
  no longer fits.
