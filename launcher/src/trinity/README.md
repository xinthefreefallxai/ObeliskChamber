# Trinity page

The launcher's page for Trinity, the shared plugin layer for EmblemWeave, fefw-recomp and ObeliskChamber, by XiØN
(github.com/XiONDiGiTaL/Trinity, MIT licence, see LICENSE in this folder). The page started as Trinity's launcher surface
(commit aa1f627, 2026-11-25) and is now ObeliskChamber's own: we change it here as needed, without sending the changes back to
Trinity. It only describes Trinity and installs Trinity Core; it never changes Trinity itself.

What we own and change here:
- `trinity-ui.js`, `trinity.css`, `trinity.png` and the adapter `../pages/trinity.js`;
- the page's text: every string is a `trinityPage.*` key (and `nav.trinity*`, `trinity.*` for the Trinity Core card) in
  `../locales/en.js`, `../locales/zh.js` and `../../locales/template.json`;
- controller navigation: cards, listings, the prefix table, capabilities and the note take focus (`tabindex="0"`), the filter
  buttons sit in a `.row` so Left/Right move between them, and Browse moves focus to the search box;
- the Trinity Core card in `../pages/trinity.js` (installed and bundled versions, a check for the latest release and its
  install, through `src-tauri/src/trinity.rs`).

What stays Trinity's, copied as is: `catalog.json`, `prefixes.json` and the validator `prefix-core.mjs`, from Trinity
v0.4.0 (commit 869f78e, 2026-12-21). Refresh them from a newer Trinity commit, by Trinity's
`integrations/sync-trinity.ps1` or by hand, and copy only these three files; the sync script's other files would overwrite
our page. Listings and capabilities use the original English catalog text.

The host cards use the [Trinity compatibility record](https://github.com/XiONDiGiTaL/Trinity/blob/d83519a81b73d844ab3a10571051c9088be3305d/docs/COMPATIBILITY.md)
from 1 January 2027. The published catalog predates the API 7 update in ObeliskChamber. Refresh the compatibility table in
`trinity-ui.js`, its date and the localized notice evidence together. A host API check alone cannot verify on-screen rendering.

The release package also carries Trinity Core itself (pinned in `game-build/release/trinity.json`, see `make-release.ps1`); the
launcher installs it into the game's `mods/TrinityCore` (the mods folder of the game update that plays: `mods` or
`mods-131072`) at Play and when this page opens, if none is installed or the installed
one is older. It leaves alone a copy without a readable `plugin.json`, and does not put back a copy the player deleted (the
`.trinity-bundled` marker in the mods folder records that it installed one).

The unmodified Trinity logo comes from [assets/brand/trinity.png](https://github.com/XiONDiGiTaL/Trinity/blob/d83519a81b73d844ab3a10571051c9088be3305d/assets/brand/trinity.png).
The catalog, validator, prefixes and bundled Core version remain pinned independently of the artwork.
