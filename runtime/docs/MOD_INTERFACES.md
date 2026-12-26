# Code-mod interfaces (NxModApi version 7)

Ported from EmblemWeave's `docs/MOD_INTERFACES.md` (cd1117d and 2edf96c, XiØN): the three ports agreed on version 6 in
fefw-recomp issue #165, version 7 matches EmblemWeave's and Trinity's NxModApi 7, and the rules below are shared. The parts
that are ObeliskChamber's own are marked.

ObeliskChamber's code-mod table (`include/nxrt/mod_api.h`) is at version 7. Version 6 appended `get_interface`; version 7
appends `notice` and changes nothing else: every earlier member keeps its position, type and meaning, so a mod compiled
against version 3, 4, 5 or 6 keeps working without recompilation.

```c
typedef const void* (*NxModGetInterfaceFn)(const struct NxModApi* api, const char* name, uint32_t version);
void (*notice)(const struct NxModApi* api, int level, const char* text);   /* version 7 */
```

`get_interface` is after `panel_visible`, and `notice` after `get_interface` (offset 208, `sizeof(NxModApi)` 216, the same
as EmblemWeave and Trinity). A mod checks `api->version` and `api->size >= offsetof(NxModApi, <member>) + sizeof(api-><member>)`
before reading either, as for every versioned member.

## On-screen notices (version 7)

`notice` shows the player a short message over the game that goes away by itself. The runtime owns drawing, placement,
queueing and expiry (`src/services/mod_notice.cpp`, `include/nxrt/mod_notice.h`, drawn by `src/gfx/overlay.cpp`; all ported
from EmblemWeave 2edf96c). The shared `nxp.notice` interface (below) offers the same queue to plugins on Trinity's layer.

| Level | Meaning | On screen |
| --- | --- | --- |
| `0` | error | 8 s, shown before anything else |
| `1` | warning | 6 s |
| `2` | information (also any unknown value) | 4 s |
| `3` | debug, lowest priority | 3 s |
| `4` | success | 4 s, information's priority |

- Any thread, including workers and `nxmod_init`. The text (UTF-8) is copied and cleaned before the call returns; `NULL`
  is ignored. Rendering happens later on the presenting thread; no mod code runs while drawing.
- One notice at a time, in the top-right corner (below the frame counter when that sits there). An error takes over from
  a lower level, which comes back afterwards with its remaining time. The same text at the same level counts up (`x2`)
  instead of queueing again, without extending its time.
- Limits: 512 bytes and 4 lines per notice (cut at a UTF-8 boundary), 32 waiting in all and 8 per mod; more are dropped.
- The menu (F1) or the on-screen keyboard pauses expiry, so a notice is not lost behind them. Notices are in screenshots.
- A mod that declines (`nxmod_early` or `nxmod_init` answers nonzero) loses the notices it queued until then.
- Without the overlay (a run with no window, or the overlay could not be made) notices are not drawn; they still queue and
  expire only when drawn, up to the limits above.

```c
if (api->version >= 7 && api->size >= offsetof(NxModApi, notice) + sizeof(api->notice))
    api->notice(api, 2, "Settings saved.");
else
    api->log(api, 2, "Settings saved.");
```

This is a different thing from the runtime's own start-up line about code mods whose hook sites this build lacks
(`services::modapi::notice()`, top centre), which stays as it was.

## Lookup rules

- **Name**: ASCII, case-sensitive, canonical `<owner>.<local-name>` with at least two dot-separated segments.
  Segments use `[a-z0-9-]` and start with a letter or digit. Upper-case, empty segments, a leading or trailing dot,
  and names over 127 bytes are invalid.
- **Version**: the caller passes the interface version it was written for. `0` asks for any compatible version.
  An interface table is append-only, so a table at version N also answers a request for an older version. A request
  for a version newer than the table the host provides returns `NULL`.
- **Existence probe**: `get_interface(api, name, 0) != NULL`. There is no separate `has()` member.
- **Invalid, unknown and incompatible names all return `NULL`**; a mod must not treat a miss as fatal.
- **Tables start with `uint32_t size` and `uint32_t version`** and grow only at the end. Check both before reading a
  member added after the version the caller was written for.
- **Thread and phase**: the lookup may be called from `nxmod_early`, `nxmod_init`, a hook or a frame callback, on any
  thread. A returned table stays valid for the run.

## Names and ownership

A name belongs to the project that defines it. A host answers for its own prefix and for the shared names it
implements; it does not synthesize another host's names.

| Name | Owner | Meaning |
| --- | --- | --- |
| `nxp.nxmod` | NXP (shared) | Version 1. The host's own `NxModApi` table. |
| `nxp.ui` | NXP (shared) | The portable panel canvas (Trinity's adapter). |
| `nxp.settings`, `nxp.files`, `nxp.frame` | NXP (shared) | The other NXP v1 services (Trinity's adapter). |
| `nxp.host` | NXP (shared) | Version 1. Host id, name, build, `NxModApi` version, ABI version, capability bits and the game's language. |
| `nxp.notice` | NXP (shared) | Version 1. The on-screen notices above (`{ size, version, post(level, text) }`), attributed to "nxp". |
| `nxp.input` | NXP (shared) | Version 1. Lends the player's input to one plugin at a time, and reads the pad and keyboard. |
| `nxp.capture` | NXP (shared) | Version 1. Writes the presented frame to a PNG, with a request id and a status. |
| `nxp.render` | NXP (shared) | Version 1. Host-owned picture controls a plugin may set. |
| `nxp.graphics` | NXP (shared) | Version 1. Read-only output, upscaler, frame generation and frame-time facts. |
| `emblemweave.*` | EmblemWeave | Host-only interfaces and game integrations. |
| `fefw-recomp.*` | fefw-recomp | Host-only interfaces and game integrations. |
| `obeliskchamber.*` | ObeliskChamber | Host-only interfaces, e.g. `obeliskchamber.list` version 1. |

This runtime answers `nxp.nxmod`, `obeliskchamber.list`, and from version 7 `nxp.host`, `nxp.notice`, `nxp.input`,
`nxp.capture`, `nxp.render` and `nxp.graphics` (all version 1; the layouts are Trinity's `include/nxp/nxp.h`, mirrored in
`include/nxrt/mod_nxp.h` and pinned by static asserts). It does not answer `nxp.ui`, `nxp.settings`, `nxp.files` or
`nxp.frame` itself: Trinity's adapter builds those from this table. A start-up log line names the shared interfaces served
(`host interfaces: ...`).

### The shared NXP interfaces (version 7)

Ported from EmblemWeave 2edf96c (XiØN, GPL-3.0-or-later), `src/services/mod_nxp_*.cpp` and `src/gfx/nxp_*_sink.cpp`. What
differs here is marked.

- **`nxp.host`**: id `obelisk-chamber` and name `ObeliskChamber` (the id Trinity's catalog uses; a build may set
  `NXRT_HOST_ID` / `NXRT_HOST_NAME`), an empty build string (this runtime defines no `NXRT_BUILD_COMMIT`), `api_version` 7,
  `abi_version` 1, and `game_language`: the BCP-47 tag (`en-US`, `ja-JP`, `zh-Hant`, ...) of the language the game runs in
  (`[system] language`), with `NXP_CAP_GAME_LANGUAGE` set. A profile with no language publishes the short table (44 bytes).
- **`nxp.input`**: `hold(id)` gives one plugin the player's input (the game then gets none, through the same check the F1
  menu uses, `Overlay::blocks_game`, or the hold alone when there is no overlay); `release(id)` gives it back. A second plugin
  is refused while one holds it. Play mode ending releases every hold; a mod that declines after holding does not (holds are by
  plugin id, not by DLL), so release before declining. `pad(buttons, axes)` reads the first open pad's raw axes and every pad's buttons (SDL order,
  before the player's mapping); `key_down(scancode)` reads the keyboard (SDL scancodes). Both work whether or not input is
  held. `mouse_delta` is not offered (NULL), as on EmblemWeave.
- **`nxp.capture`**: `request_png(path)` asks for the next presented frame as a PNG and answers an id (0 = refused: a path
  that is empty, too long, not `.png`, or has a `..` part); `status(id)` says pending, done or failed. One request is in the
  renderer at a time; more wait their turn. A screenshot already in the renderer (the player's or the game's) makes the
  request fail rather than overwrite it; one asked for later replaces the mod's, which then fails. Offered once the renderer is attached to play mode (so not yet in `nxmod_early`) until play mode ends. *Here*: the
  renderer resolves a screenshot it cannot take (allocation failure, a swapchain that cannot be read back) as failed instead
  of leaving it pending, and a screenshot request that replaces one not yet taken (a test script's or the shot mode's) reports
  the replaced one failed. On an HDR display the PNG is the picture clipped to SDR, and the renderer also writes
  `<name>.hdrmap.png` and `<name>.pfm` beside it, as for every screenshot there.
- **`nxp.render`** (*differs*): this runtime has no scene grade, so only `NXP_RENDER_CAP_PICTURE` is offered. An accepted grade's
  contrast, saturation, black level and gamma replace the player's picture controls while it is active (`extras::set_mod_picture`);
  the colour-blind filter stays the player's; `clear_grade` gives the player's controls back. Exposure, shadows and highlights have
  no pass here, so a grade that sets any of them away from neutral (0, 1, 1) is refused (`set_grade` answers 0, as the contract
  asks for a capability not advertised). An enabled grade with neutral picture values still replaces the player's controls (a flat picture). No new GPU work: it is the picture pass the player's controls already use, and with no mod grade the
  frame is unchanged. `frame_info` answers 0.
- **`nxp.graphics`** (*differs in detail*): output size and kind (SDR, HDR10, scRGB), paper white and peak nits, the upscaler,
  frame generation as the backend last reported it (`dlss-g`, `fsr3`, `on` for another backend, or `off`), the present step's adjustment (`picture`,
  `colour-blind` or `none`), flags (picture on, sharpening with FSR 1/NIS, frame generation, HDR scene, HDR output), and frame
  counts and recent frame times. No GPU handle crosses it.

### `obeliskchamber.list` (version 1, ObeliskChamber)

```c
#define NXMOD_LIST_INTERFACE "obeliskchamber.list"
typedef struct NxModListApi {
    uint32_t size;      /* sizeof(NxModListApi) of the runtime */
    uint32_t version;   /* 1 */
    int (*open_list)(Ctx* c, uint64_t item, const struct NxModList* list);
} NxModListApi;
```

`open_list` is the list screen of version 4: called from the confirm handler of one of the game's menu items with that
item and the handler's `Ctx`, it opens a screen of rows in the game's own style and returns 1, or 0 when the game module
offers none or it cannot be made. In versions 4 and 5 it shares its member with `add_panel` (mod_api.h, "Two version 4s");
that member stays for mods built before version 6, but a new mod asks for the list screen by name:

```c
#include <stddef.h>   /* offsetof */
const NxModListApi* list = NULL;
if (api->version >= 6 && api->size >= offsetof(NxModApi, get_interface) + sizeof(api->get_interface))
    list = (const NxModListApi*)api->get_interface(api, NXMOD_LIST_INTERFACE, 1);
if (list) list->open_list(c, item, &my_list);   /* NULL on EmblemWeave and fefw-recomp: no list screen there */
```

`nxp.nxmod` is the bridge to the legacy table and is registered by the runtime itself. It answers the `api` pointer
the caller was given: the table itself, not a copy. That table keeps its existing `version`-then-`size` order and
its own version field; it is the one bridged table, not a new interface structure. A plugin built on a shared layer
gets hooks, `call_guest`, guest memory and file edits through it on every host that has version 6.

`get_interface(api, "nxp.nxmod", 1) == api` is the expected result. Version 2 of that name does not exist.

## Registration

Registration lives in `include/nxrt/mod_interfaces.h` and `src/services/mod_interfaces.cpp`.

```cpp
nxrt::nxmod::InterfaceRegistry& r = nxrt::nxmod::interfaces();
r.add("obeliskchamber.list", 1, &list_table);           // a fixed table
r.add_resolver("nxp.nxmod", 1, resolve_native_api);     // a table that depends on the caller
```

Rules enforced by the registry:

- the name must be canonical (see above) and the version must be at least 1;
- the table (or resolver) must not be null;
- a name is registered once. A second registration is refused, including the same table at another version:
  replacing a live table would give two mods different answers for one name. A duplicate is a host bug, not a
  negotiation;
- a resolver receives the `NxModApi` passed to `get_interface`; the registry lock is not held while it runs, and its
  result must stay valid for the run.

A host adds its interfaces before it loads mods. `nxp.nxmod` and the shared NXP interfaces (version 1) are registered on
first use; here `obeliskchamber.list` is added by `register_interfaces()` (services/mods_dll.cpp) at the start of
`load_dll_mods`, which also builds the registry and logs the `host interfaces` line.

## Version 5 here and EmblemWeave's version 4

ObeliskChamber's version 5 is EmblemWeave's version 4 (`add_panel`, `panel_visible` at the same places), except that the
`add_panel` member is also this runtime's version-4 `open_list`: the runtime tells the two apart by the first argument
(the calling game thread's `Ctx` for `open_list`, a title for `add_panel`). EmblemWeave goes from 4 to 6 and never had
that meaning. A mod must not infer `open_list` from `api->version >= 5`; from version 6 it asks for
`obeliskchamber.list` by name, which every other host answers with NULL.

## Tests

`tests/test_mod_api.cpp` (group `mod_api`, ported from EmblemWeave without its fixture mod DLL) covers:

- compile-time offsets for every version-3/4/5 member, `get_interface` as the last member, and `open_list` sharing
  `add_panel`'s member;
- registration, lookup, version 0, older/newer requests, unknown and invalid names, duplicates and bad versions;
- the `nxp.nxmod` bridge through the real `get_interface`, including names this host does not own;
- `obeliskchamber.list`: registered once, its table's size and version, and that an alias (`oc.list`) is not a lookup
  name.
- version 7: `notice` appended after `get_interface` at offset 208, `sizeof(NxModApi)` 216.

`tests/test_mod_notice.cpp` (group `mod_notice`: text copying and limits, levels, priority, duplicates, flood caps, worker
threads, shutdown, owner release, the `nxp.notice` bridge) and `tests/test_mod_nxp.cpp` (group `nxmod_nxp`: input hold and
readers, capture paths, ids and queueing, render validation and the picture overlay, graphics, host and language tags) are
ported from EmblemWeave 2edf96c, without its two fixture mod DLLs.
