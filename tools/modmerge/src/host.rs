//! Where the player plays: ObeliskChamber, or an emulator. Each reads a mods folder its own way, and the merge must follow the
//! same rules to be right there:
//!
//! - ObeliskChamber: each mod's `mod.ini` switches its parts (`romfs = off`...), folders starting with `-`, `_` or `.` are skipped,
//!   mods load in name-byte order.
//! - The yuzu family (Eden and its forks): no mod.ini; the emulator's own list of switched-off add-ons (its settings file,
//!   `[DisabledAddOns]`) leaves mods out; every sub-folder counts; mod folders are sorted by name bytes and the first one that
//!   has a file wins it (yuzu `PatchManager::PatchRomFS`, `std::sort` by `GetName()`, `LayeredVfsDirectory` returns the first
//!   layer's file).
//! - fefw-recomp and EmblemWeave (which carries its own fefw-recomp): no mod.ini; a folder starting with `-` or `_` is off; mods
//!   are sorted by name ignoring case and the LAST one that has a file wins it (fefw-recomp docs/MODS.md "whose name sorts last
//!   wins", common.cpp installed_mods `_stricmp` sort, fs_romfs.cpp lays each overlay over the ones before). Code patches are
//!   read by the recomp rules, `.sites` hooks and DLL mods load.
//! - Ryujinx: no mod.ini; `games/<title id>/mods.json` switches mods off; mods are taken in the order Windows lists the folder
//!   (NTFS: names compared ignoring case) and the first one that has a file wins it (Ryujinx `ModLoader.AddFiles`: a later copy
//!   of a path already added is skipped).
//!
//! The rules are set once for the process (the app and the command line set them before any merge); unset = ObeliskChamber.

use std::path::Path;
use std::sync::RwLock;

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum Kind {
    #[default]
    ObeliskChamber,
    YuzuFamily,
    Ryujinx,
    /// fefw-recomp.
    FefwRecomp,
    /// EmblemWeave: fefw-recomp's mod folder rules, its own patch reader (the recomp rules).
    EmblemWeave,
}

/// fefw-recomp and EmblemWeave share one mods-folder runtime.
pub fn fefw_family() -> bool {
    matches!(kind(), Kind::FefwRecomp | Kind::EmblemWeave)
}

#[derive(Clone, Debug, Default)]
pub struct Host {
    pub kind: Kind,
    /// Mod folder names (lower case) the emulator has switched off.
    pub off: Vec<String>,
    /// Ryujinx: switched-off paths (lower case, `/` separators); a mod is off when its path contains one, as Ryujinx matches.
    pub off_paths: Vec<String>,
}

static HOST: RwLock<Option<Host>> = RwLock::new(None);

pub fn set(h: Host) {
    *HOST.write().unwrap() = Some(h);
}

pub fn kind() -> Kind {
    HOST.read().unwrap().as_ref().map(|h| h.kind).unwrap_or_default()
}

/// The mod's `mod.ini` counts (ObeliskChamber only).
pub fn reads_mod_ini() -> bool {
    kind() == Kind::ObeliskChamber
}

/// The emulator has switched this mod folder off.
pub fn is_off(dir: &Path) -> bool {
    let g = HOST.read().unwrap();
    let Some(h) = g.as_ref() else { return false };
    let Some(n) = dir.file_name() else { return false };
    let n = n.to_string_lossy().to_lowercase();
    if h.off.iter().any(|o| *o == n) {
        return true;
    }
    let full = norm_path(&dir.to_string_lossy());
    h.off_paths.iter().any(|p| !p.is_empty() && (full.contains(p.as_str()) || format!("{full}/romfs").contains(p.as_str())))
}

fn norm_path(p: &str) -> String {
    p.replace('\\', "/").trim_end_matches('/').to_lowercase()
}

/// How deep below the mods folder a mod folder may be: the yuzu family reads only the title folder's own sub-folders.
pub fn mod_depth() -> u32 {
    if kind() == Kind::YuzuFamily { 1 } else { 4 }
}

/// Folders starting with `-`, `_` or `.` are not mods (the recomps' way to set a mod aside; emulators read them all).
pub fn skips_prefixed() -> bool {
    kind() == Kind::ObeliskChamber || fefw_family()
}

/// `.sites` hooks and DLL code mods load (the recomps); an emulator loads only patch files.
pub fn loads_code_mods() -> bool {
    kind() == Kind::ObeliskChamber || fefw_family()
}

/// Code patches are read by the recomp rules (EmblemWeave, apps/emblemweave/src/patches.rs) rather than the emulator's.
pub fn recomp_patch_rules() -> bool {
    kind() == Kind::EmblemWeave
}

/// Code patches are read by fefw-recomp's own Set up reader (game-build/release/fefw_build.py parse_pchtxt).
pub fn fefw_patch_rules() -> bool {
    kind() == Kind::FefwRecomp
}

/// The host gives a file to the last mod in its order (fefw-recomp, EmblemWeave), so the merged mod must sort last.
pub fn last_wins() -> bool {
    fefw_family()
}

/// Load-order compare of two mod names: name bytes, or ignoring case for Ryujinx on Windows.
pub fn order(a: &str, b: &str) -> std::cmp::Ordering {
    order_for(kind(), a, b)
}

fn order_for(k: Kind, a: &str, b: &str) -> std::cmp::Ordering {
    if matches!(k, Kind::FefwRecomp | Kind::EmblemWeave) {
        // _stricmp: A-Z folded to lower case, every other byte as is (so '_' and '[' sort after the letters' upper case but
        // before their lower case)
        let fold = |s: &str| s.bytes().map(|c| c.to_ascii_lowercase()).collect::<Vec<u8>>();
        fold(a).cmp(&fold(b)).then_with(|| a.cmp(b))
    } else if k == Kind::Ryujinx {
        a.to_uppercase().cmp(&b.to_uppercase()).then_with(|| a.cmp(b))
    } else {
        a.as_bytes().cmp(b.as_bytes())
    }
}

/// Title folder names are 16 hex digits; yuzu's settings file keys add-ons by the title id as a decimal number.
fn title_id(dir: &Path) -> Option<u64> {
    dir.ancestors().filter_map(|a| a.file_name()).map(|n| n.to_string_lossy().into_owned()).find(|n| n.len() == 16 && n.bytes().all(|c| c.is_ascii_hexdigit())).and_then(|n| u64::from_str_radix(&n, 16).ok())
}

/// The add-ons switched off for the title whose mods are in `mods_root`, from a yuzu-family settings file (`qt-config.ini`):
/// `[DisabledAddOns]` with `N\title_id=<decimal>`, `N\disabled\M\d=<name>`.
pub fn yuzu_disabled(config: &str, mods_root: &Path) -> Vec<String> {
    let Some(tid) = title_id(mods_root) else { return Vec::new() };
    let mut in_sec = false;
    let mut tids: std::collections::HashMap<String, u64> = Default::default();
    let mut names: Vec<(String, String)> = Vec::new();
    for line in config.trim_start_matches('\u{feff}').lines() {
        let l = line.trim();
        if l.starts_with('[') {
            in_sec = l.eq_ignore_ascii_case("[DisabledAddOns]");
            continue;
        }
        if !in_sec {
            continue;
        }
        let Some((k, v)) = l.split_once('=') else { continue };
        let parts: Vec<&str> = k.trim().split('\\').collect();
        match parts.as_slice() {
            [n, "title_id"] => {
                if let Ok(t) = v.trim().parse::<u64>() {
                    tids.insert(n.to_string(), t);
                }
            }
            [n, "disabled", _, "d"] => names.push((n.to_string(), v.trim().trim_matches('"').to_string())),
            _ => {}
        }
    }
    names.into_iter().filter(|(n, _)| tids.get(n) == Some(&tid)).map(|(_, m)| m.to_lowercase()).collect()
}

/// A JSON string body (after the opening quote) up to its closing quote, with escapes decoded (System.Text.Json writes `'`, `&`,
/// `+`, `<`, `>` and every non-ASCII character as `\uXXXX`).
fn json_string(s: &str) -> String {
    let mut v = String::new();
    let mut it = s.chars();
    let hex4 = |it: &mut std::str::Chars| -> Option<u32> { u32::from_str_radix(&it.by_ref().take(4).collect::<String>(), 16).ok() };
    while let Some(c) = it.next() {
        match c {
            '"' => break,
            '\\' => match it.next() {
                Some('n') => v.push('\n'),
                Some('t') => v.push('\t'),
                Some('r') => v.push('\r'),
                Some('b') => v.push('\u{8}'),
                Some('f') => v.push('\u{c}'),
                Some('u') => {
                    let Some(hi) = hex4(&mut it) else { continue };
                    let code = if (0xd800..0xdc00).contains(&hi) {
                        let mut look = it.clone();
                        if look.next() == Some('\\') && look.next() == Some('u') {
                            match hex4(&mut look) {
                                Some(lo) if (0xdc00..0xe000).contains(&lo) => {
                                    it = look;
                                    0x10000 + ((hi - 0xd800) << 10) + (lo - 0xdc00)
                                }
                                _ => 0xfffd,
                            }
                        } else {
                            0xfffd
                        }
                    } else {
                        hi
                    };
                    v.push(char::from_u32(code).unwrap_or('\u{fffd}'));
                }
                Some(o) => v.push(o),
                None => break,
            },
            o => v.push(o),
        }
    }
    v
}

/// The mods switched off in a Ryujinx `mods.json` (`{"mods":[{"name":..,"path":..,"enabled":false}]}`): the last part of each
/// switched-off path (Ryujinx matches a mod's folder when its path contains the listed one).
pub fn ryujinx_disabled(json: &str) -> (Vec<String>, Vec<String>) {
    // a small reader for this one shape: split into objects, read "path" and "enabled"
    let mut out = Vec::new();
    let mut paths = Vec::new();
    for obj in json.split('{').skip(1) {
        let obj = obj.split('}').next().unwrap_or("");
        let field = |k: &str| -> Option<String> {
            let at = obj.find(&format!("\"{k}\""))?;
            let rest = obj[at + k.len() + 2..].trim_start().strip_prefix(':')?.trim_start();
            if let Some(s) = rest.strip_prefix('"') {
                Some(json_string(s))
            } else {
                Some(rest.split([',', '}']).next().unwrap_or("").trim().to_string())
            }
        };
        if field("enabled").as_deref() == Some("false") {
            if let Some(p) = field("path") {
                paths.push(norm_path(&p));
                let p = p.trim_end_matches(['/', '\\']);
                // the listed path may end in the mod folder or in its romfs/exefs folder
                let mut parts = p.rsplit(['/', '\\']);
                let last = parts.next().unwrap_or("");
                let name = if ["romfs", "exefs"].iter().any(|k| last.eq_ignore_ascii_case(k)) { parts.next().unwrap_or("") } else { last };
                if !name.is_empty() {
                    out.push(name.to_lowercase());
                }
            }
        }
    }
    (out, paths)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn yuzu_list_for_this_title_only() {
        let cfg = "[UI]\nx=1\n[DisabledAddOns]\nsize=2\n1\\title_id=72057594037927936\n1\\disabled\\size=1\n1\\disabled\\1\\d=Other Game Mod\n2\\title_id=81985529216486895\n2\\disabled\\size=2\n2\\disabled\\1\\d=Hard Mode\n2\\disabled\\2\\d=Update\n";
        // 81985529216486895 = 0x0123456789ABCDEF
        let off = yuzu_disabled(cfg, Path::new("/x/load/0123456789ABCDEF"));
        assert_eq!(off, vec!["hard mode".to_string(), "update".to_string()]);
        assert!(yuzu_disabled(cfg, Path::new("/x/load")).is_empty());
    }

    #[test]
    fn ryujinx_list() {
        let j = r#"{"mods":[{"name":"A","path":"C:\\R\\mods\\contents\\0123456789abcdef\\Kai\u0027s Mode","enabled":false},{"name":"B","path":"C:\\R\\mods\\contents\\0123456789abcdef\\Shops\\romfs","enabled":true},{"name":"C","path":"/r/mods/contents/0123456789abcdef/Titl\u00e9 \ud83d\ude00/romfs","enabled": false}]}"#;
        let (names, paths) = ryujinx_disabled(j);
        assert_eq!(names, vec!["kai's mode".to_string(), "titlé 😀".to_string()]);
        assert_eq!(paths[0], "c:/r/mods/contents/0123456789abcdef/kai's mode");
    }

    #[test]
    fn ryujinx_order_ignores_case() {
        assert_eq!(order_for(Kind::Ryujinx, "a mod", "B mod"), std::cmp::Ordering::Less);
        assert_eq!(order_for(Kind::YuzuFamily, "a mod", "B mod"), std::cmp::Ordering::Greater);
        // _stricmp folds to lower case: '[' (0x5b) and '_' (0x5f) sort before 'b', 'z_fix' before 'zz-merged'
        assert_eq!(order_for(Kind::FefwRecomp, "[HD] Textures", "Better Maps"), std::cmp::Ordering::Less);
        assert_eq!(order_for(Kind::FefwRecomp, "z_fix", "zz-Merged"), std::cmp::Ordering::Less);
    }
}
