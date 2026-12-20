//! obelisk-modmerge: merges mods that change the same game files.
//!
//! Every input file comes from the player's own machine: the game's original from their dump (the base of a three-way merge) and
//! each mod's copy. Nothing from the game is in this crate; its tests build their own small files.
//!
//! - `table`: the game's data tables (`romfs/GameData/**/*.bin`): read and write, byte for byte.
//! - `rows`: row lists found from the pointer layout, and a line-by-line diff of two copies.
//! - `merge3`: two mods' changes to one row list set against each other (conflicts, field merges, where added rows go).
//! - `write`: the merged table (vanilla with both mods' planned rows), laid out again.
//! - `code`: code conflicts in the mods folder (same bytes patched, same hook site, a patch over a site, one function changed
//!   by several mods).
//! - `folder`: a whole mods folder: every RomFS clash merged in load order into one more mod, `00-Merged`.
//! - `host`: where the player plays (ObeliskChamber or an emulator) and that host's rules for a mods folder.
//! - `model`: a table as named objects (records, arrays, strings), for comparing two copies wherever each put things.

pub mod code;
pub mod folder;
pub mod host;
pub mod merge3;
pub mod model;
pub mod rows;
pub mod table;
pub mod write;
