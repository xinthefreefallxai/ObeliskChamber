# Trinity (vendored)

The Trinity launcher page: the shared plugin layer for EmblemWeave, fefw-recomp and ObeliskChamber, by XiØN
(github.com/XiONDiGiTaL/Trinity, MIT licence, see LICENSE in this folder).

Copied by Trinity's `integrations/sync-trinity.ps1`: `catalog.json` and `prefixes.json` from Trinity commit 4c1cf19
(2026-11-30); `prefix-core.mjs`, `trinity-ui.js`, `trinity.css`, `trinity.png` and the ObeliskChamber adapter
(`../pages/trinity.js`) are unchanged in Trinity since aa1f627 (2026-11-25). The page is wired in by Trinity's
`integrations/patches/obelisk-launcher.patch` (the `PAGES` entry in `main.js`, the CSS import and the `nav.trinity` /
`nav.trinityHelp` strings).

Local changes, each marked "ObeliskChamber change" in `trinity-ui.js` and offered to Trinity:
- the ObeliskChamber note is player-facing text, not a test note about the 0.3.2 package;
- an `arrow-down` icon, which the Browse button asks for (upstream drew the fallback cube);
- "The shared prefix proposal" in place of a reference to issue #165;
- the filter buttons sit in a `.row`, so Left/Right move between them on a pad;
- `../pages/trinity.js` fills the help box with `nav.trinityHelp` and adds a Trinity Core card (installed and bundled versions, a
  check for the latest release and its install, through `src-tauri/src/trinity.rs`).

The release package also carries Trinity Core itself (pinned in `game-build/release/trinity.json`, see `make-release.ps1`); the
launcher installs it into the game's `mods/TrinityCore` at Play when none is installed or the installed one is older.

Otherwise change these files in Trinity and copy them again with the sync script, then re-apply the local changes.
