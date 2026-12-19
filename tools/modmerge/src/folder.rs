//! A whole mods folder: every RomFS file two or more mods replace, merged where it is a data table, and the result written as one
//! more mod (`00-Merged` by default) that wins over the others because its name sorts first. The mods themselves are never changed.
//!
//! Order follows the game (docs/MODDING.md, Load order): the mod whose name sorts first by name bytes wins a data file (a mod in a
//! title ID folder sorts by its own name), or the last with [fs] mod_priority = last. Several mods are merged in that order: the
//! winner first, then each next mod merged into the result, so "A" in a conflict is always the side that would win anyway.
//! A file that is not a table, or has no original in the dump, can't be merged: the report names the mod whose copy the game uses.

use std::collections::BTreeMap;
use std::fs;
use std::path::{Path, PathBuf};

use crate::code::find_mods;
use crate::merge3::Pick;
use crate::table::Table;
use crate::write::{merge_two, ConflictNote};

/// Written into the output folder so a later run knows the folder is the merger's own and may replace what is in it.
pub const MARKER: &str = "merged_by_obelisk_modmerge.txt";

#[derive(Debug)]
pub enum Outcome {
    /// Merged: each step's conflicts, with the mod merged in at that step.
    Merged { steps: Vec<(String, Vec<ConflictNote>)> },
    /// Not merged: why, and the mod whose copy the game uses.
    WholeFile { why: String, used: String },
}

#[derive(Debug)]
pub struct FileClash {
    /// Path inside romfs/, as the winning mod spells it.
    pub path: String,
    /// The mods with a copy, winner first.
    pub mods: Vec<String>,
    pub outcome: Outcome,
}

#[derive(Debug, Default)]
pub struct FolderReport {
    pub mods: Vec<String>,
    pub files: Vec<FileClash>,
    /// Files written into the output mod.
    pub written: Vec<PathBuf>,
}

fn romfs_on(dir: &Path) -> bool {
    let Ok(b) = fs::read(dir.join("mod.ini")) else { return true };
    let mut on = true;
    for line in String::from_utf8_lossy(&b).trim_start_matches('\u{feff}').lines() {
        let line = line.split(['#', ';']).next().unwrap_or("");
        let Some((k, v)) = line.split_once('=') else { continue };
        if k.trim().eq_ignore_ascii_case("romfs") {
            on = !matches!(v.trim().to_ascii_lowercase().as_str(), "off" | "0" | "false" | "no");
        }
    }
    on
}

/// A mod's name as the load order sorts it: inside a title ID folder, its own name.
fn order_name(name: &str) -> &str {
    let parts: Vec<&str> = name.split('/').collect();
    match parts.iter().rposition(|p| p.len() == 16 && p.bytes().all(|c| c.is_ascii_hexdigit())) {
        Some(i) if i + 1 < parts.len() => &name[name.len() - parts[i + 1..].join("/").len()..],
        _ => name,
    }
}

fn files_below(d: &Path, rel: &str, out: &mut Vec<String>) {
    let Ok(rd) = fs::read_dir(d) else { return };
    for e in rd.flatten() {
        let n = e.file_name().to_string_lossy().into_owned();
        let r = if rel.is_empty() { n.clone() } else { format!("{rel}/{n}") };
        if e.path().is_dir() {
            files_below(&e.path(), &r, out);
        } else {
            out.push(r);
        }
    }
}

/// Finds a path inside `root` ignoring ASCII case (the game's rule), or None.
fn find_ci(root: &Path, rel: &str) -> Option<PathBuf> {
    let mut at = root.to_path_buf();
    for part in rel.split('/') {
        let exact = at.join(part);
        if exact.exists() {
            at = exact;
            continue;
        }
        let rd = fs::read_dir(&at).ok()?;
        at = rd.flatten().find(|e| e.file_name().to_string_lossy().eq_ignore_ascii_case(part))?.path();
    }
    Some(at)
}

/// Merges the RomFS clashes of the mods in `mods_root` against the dump's `romfs` folder. With `write`, the merged tables go into
/// `mods_root/<out_name>/romfs/`, which is cleared first when it carries the marker (and refused when it exists without it).
/// `pick(path, row name, row number)` answers a conflict; None keeps the winner's version.
pub fn merge_folder(
    dump_romfs: &Path,
    mods_root: &Path,
    out_name: &str,
    first_wins: bool,
    write: bool,
    pick: &dyn Fn(&str, &str, usize) -> Option<Pick>,
) -> Result<FolderReport, String> {
    let mut mods: Vec<(String, PathBuf)> =
        find_mods(mods_root).into_iter().filter(|(n, d)| n != out_name && d.join("romfs").is_dir() && romfs_on(d)).collect();
    mods.sort_by(|a, b| order_name(&a.0).as_bytes().cmp(order_name(&b.0).as_bytes()));
    if !first_wins {
        mods.reverse();
    }
    let mut rep = FolderReport { mods: mods.iter().map(|(n, _)| n.clone()).collect(), ..Default::default() };
    // lower-case path -> (spelling, mods with a copy in winning order)
    let mut by_path: BTreeMap<String, (String, Vec<usize>)> = BTreeMap::new();
    for (i, (_, d)) in mods.iter().enumerate() {
        let mut files = Vec::new();
        files_below(&d.join("romfs"), "", &mut files);
        for f in files {
            let e = by_path.entry(f.to_ascii_lowercase()).or_insert_with(|| (f.clone(), Vec::new()));
            if !e.1.contains(&i) {
                e.1.push(i);
            }
        }
    }
    let out_root = mods_root.join(out_name);
    if write {
        if out_root.exists() {
            if !out_root.join(MARKER).is_file() {
                return Err(format!("{} exists and is not the merger's own folder; rename it or choose another name", out_root.display()));
            }
            fs::remove_dir_all(out_root.join("romfs")).or_else(|e| if e.kind() == std::io::ErrorKind::NotFound { Ok(()) } else { Err(e) }).map_err(|e| e.to_string())?;
        }
    }
    for (_, (path, idx)) in by_path {
        if idx.len() < 2 {
            continue;
        }
        let names: Vec<String> = idx.iter().map(|&i| mods[i].0.clone()).collect();
        let copies: Vec<PathBuf> = idx.iter().map(|&i| find_ci(&mods[i].1.join("romfs"), &path).unwrap()).collect();
        let whole = |why: String| FileClash { path: path.clone(), mods: names.clone(), outcome: Outcome::WholeFile { why, used: names[0].clone() } };
        let read = |p: &Path| fs::read(p).ok().and_then(|b| Table::read(&b).ok());
        let Some(base) = find_ci(dump_romfs, &path).and_then(|p| read(&p)) else {
            let why = if find_ci(dump_romfs, &path).is_some() { "not a data table" } else { "not in the game (added by the mods)" };
            rep.files.push(whole(why.into()));
            continue;
        };
        let tables: Option<Vec<Table>> = copies.iter().map(|p| read(p)).collect();
        let Some(tables) = tables else {
            rep.files.push(whole("a mod's copy is not a data table".into()));
            continue;
        };
        let mut acc = tables[0].clone();
        let mut steps = Vec::new();
        for (k, t) in tables.iter().enumerate().skip(1) {
            let (m, r) = merge_two(&base, &acc, t, &|row: &str, x: usize| pick(&path, row, x));
            acc = Table::read(&m.write()).map_err(|e| format!("{path}: the merged table does not read back: {e}"))?;
            steps.push((names[k].clone(), r.conflicts));
        }
        if write {
            let dst = out_root.join("romfs").join(&path);
            fs::create_dir_all(dst.parent().unwrap()).map_err(|e| e.to_string())?;
            fs::write(&dst, acc.write()).map_err(|e| format!("{}: {e}", dst.display()))?;
            rep.written.push(dst);
        }
        rep.files.push(FileClash { path, mods: names, outcome: Outcome::Merged { steps } });
    }
    if write && !rep.written.is_empty() {
        let mut note = String::from("Made by obelisk-modmerge from these mods' RomFS clashes (winner first). Run it again after changing your mods.\n");
        for f in &rep.files {
            note += &format!("{}: {}\n", f.path, f.mods.join(", "));
        }
        fs::write(out_root.join(MARKER), note).map_err(|e| e.to_string())?;
    }
    Ok(rep)
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::rows::tests::row_table;

    #[test]
    fn three_mods_merge_in_load_order_and_other_files_are_reported() {
        let dir = std::env::temp_dir().join(format!("obmm_folder_{}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        let dump = dir.join("romfs");
        let mods = dir.join("mods");
        let v = [(1, "A", 7), (2, "B", 3), (3, "C", 9), (4, "D", 1), (5, "E", 4)];
        let put = |p: PathBuf, b: Vec<u8>| {
            fs::create_dir_all(p.parent().unwrap()).unwrap();
            fs::write(p, b).unwrap();
        };
        put(dump.join("GameData/T.bin"), row_table(&v).write());
        put(dump.join("GameData/Pic.dat"), b"x".to_vec());
        put(mods.join("Mod 1/romfs/gamedata/t.bin"), row_table(&[v[0], (9, "N1", 5), v[1], v[2], v[3], v[4]]).write());
        put(mods.join("Mod 2/romfs/GameData/T.bin"), row_table(&[v[0], v[1], v[2], (8, "N2", 6), v[3], v[4]]).write());
        put(mods.join("Mod 3/romfs/GameData/T.bin"), row_table(&[v[0], v[1], (2, "C", 10), v[3], v[4]]).write());
        put(mods.join("Mod 1/romfs/GameData/Pic.dat"), b"1".to_vec());
        put(mods.join("Mod 3/romfs/GameData/Pic.dat"), b"3".to_vec());
        put(mods.join("Mod 2/mod.ini"), b"romfs = on\n".to_vec());
        let rep = merge_folder(&dump, &mods, "00-Merged", true, true, &|_, _, _| None).unwrap();
        assert_eq!(rep.mods, vec!["Mod 1", "Mod 2", "Mod 3"]);
        assert_eq!(rep.files.len(), 2);
        let pic = rep.files.iter().find(|f| f.path.ends_with("Pic.dat")).unwrap();
        assert!(matches!(&pic.outcome, Outcome::WholeFile { used, .. } if used == "Mod 1"));
        let t = rep.files.iter().find(|f| f.path.to_ascii_lowercase().ends_with("t.bin")).unwrap();
        assert!(matches!(&t.outcome, Outcome::Merged { steps } if steps.len() == 2));
        assert_eq!(rep.written.len(), 1);
        let merged = Table::read(&fs::read(&rep.written[0]).unwrap()).unwrap();
        let vm = crate::rows::View::new(&merged);
        let l = vm.row_list_at(0, 4).unwrap();
        let names: Vec<String> = (0..l.count).map(|i| vm.row_name(l.row_at(i), l.stride)).collect();
        assert_eq!(names, vec!["A", "N1", "B", "C", "N2", "D", "E"]);
        assert!(mods.join("00-Merged").join(MARKER).is_file());
        // a second run replaces its own folder; a folder that is not the merger's is refused
        merge_folder(&dump, &mods, "00-Merged", true, true, &|_, _, _| None).unwrap();
        fs::create_dir_all(mods.join("Mine/romfs")).unwrap();
        assert!(merge_folder(&dump, &mods, "Mine", true, true, &|_, _, _| None).is_err());
        let _ = fs::remove_dir_all(&dir);
    }
}
