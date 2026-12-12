# Native Linux build: setup.py and the build farm

A builder host (system Zig, `tools/.venv` Python, the .NET 10 SDK for the translator) turns the .nup into a finished game folder per CPU
variant; clients copy that folder and only run the game. Nothing here is a launcher.

```
game-build/scripts/build_fefw_rt.sh --build-dir work/rt --sdk work/sdk            # libfefw_rt.a + sdk/ (FEFW_ZIG picks the zig)
game-build/scripts/build_harness_linux.sh work/harness-linux                       # shader translator (tools/shaders, .NET 10 SDK)
game-build/scripts/stage_release_linux.sh work/sdk work/stage work/harness-linux   # tools/build, tools/shaders, tools/spirv_harness, fonts, locales
tools/.venv/bin/python -I work/stage/tools/build/setup.py --game <.nup | dump> --install <folder> [--cpu znver2|znver3|znver5|fma|compat]
```

`setup.py` unpacks a .nup into `<install>/nup_dump` (or reads a dump), builds the ELF `ObeliskChamber` (`fefw_build.py`), translates the
shaders into `shader_cache/spirv`, writes `ObeliskChamber.ini` and the `.farm/` files. Every step is skipped when current; `--check` prints
one JSON line (exit 0 current, 3 not). Zig: `tools/build/zig/zig`, else `FEFW_ZIG`, else `zig` on PATH.

## CPU variants

`fma` (default `auto` on a machine with FMA3) and `compat` are the portable builds. `znver2` (Steam Deck, Ryzen 3000/4000), `znver3`
(Ryzen 5000/6000) and `znver5` (Ryzen 9000, AVX-512) compile the lifted code with `-mcpu=znverN`: faster, but only for that family or newer
(znver5: Zen 5 only). `auto` never picks them. The runtime checks only the FMA build's features at start, so publish a variant only to
hosts of its class. The variant is in `build/done.json` and `.farm/manifest`; changing `--cpu` recompiles (the lift is kept).

## Relocatable install

Paths inside the install folder are written relative to it (`exefs`, `nup_dump/updates/131072/romfs`, `shader_cache/spirv`, `save`), and
the runtime resolves relative paths against the working directory. `./ObeliskChamber` started from another folder moves to the exe's folder
when the ini is beside it (and none is in the working directory). A dump folder outside the install keeps an absolute romfs path
(`relocatable=0`); use the .nup, or a dump folder inside the install, for a folder you publish.

## `.farm/`

- `manifest`: `key=value` lines: `main_build_id`, `variant`, `build_id` (`<variant>.<exe sha256[:12]>`), `exe_sha256`, `romfs` and `romfs_id`
  (16 hex digits over every romfs file's path, size and mtime: a client with the same id skips comparing the 250k files; an unpack
  gets new mtimes, so keep the folder's romfs between builds), `relocatable`.
- `per-host`: rsync patterns (`--exclude-from`) for files that belong to the playing machine: never publish, never overwrite or delete on a
  pull: `ObeliskChamber.ini`, `controls.ini`, `pipeline_cache.bin`, `pipeline_keys.bin*`, logs, crash reports, `save/`, `mods/`,
  `shader_cache/bc7/`, `shader_cache/spirv.preload.pack*`, `build_options.json`.
- `build-only`: build intermediates a client does not need: `build/`, `nup_dump/base/` (the update's romfs is complete), the shader corpus.

A publish is `rsync -a --exclude-from=.farm/per-host --exclude-from=.farm/build-only <install>/ <dest>/`; a client's pull adds
`--exclude-from` of the same `per-host` list (from the manifest it read first).
