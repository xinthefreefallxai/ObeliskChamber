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

/// The list the game reads in a merged mod (runtime services_api.h): DLL edits already in its files, which the game then skips.
pub const DLL_EDITS: &str = "dll_edits.tsv";

/// One code mod's edit of one file from a capture run (`ObeliskChamber.exe --capture-edits <folder>`, `<folder>/dll_edits.tsv`).
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct DllEdit {
    /// Position in the order the game runs the edits.
    pub order: usize,
    pub folder: String,
    pub dll: String,
    pub fingerprint: String,
    /// Image path in lower case ("/gamedata/assettable.bin").
    pub key: String,
    /// The capture ran the edit twice and got the same file (false: the list says "changes", a random or counting edit, or says
    /// nothing, a list from a game build that did not check).
    pub steady: bool,
}

impl DllEdit {
    /// This edit's copy of the file in the capture folder, if it is there.
    pub fn copy(&self, capture: &Path) -> Option<PathBuf> {
        find_ci(&capture.join(&self.folder).join(&self.dll).join("romfs"), self.key.trim_start_matches('/'))
    }
}

/// Reads a capture run's list.
pub fn read_dll_edits(dir: &Path) -> Result<Vec<DllEdit>, String> {
    let p = dir.join(DLL_EDITS);
    let t = fs::read_to_string(&p).map_err(|e| format!("{}: {e} (run ObeliskChamber.exe --capture-edits first)", p.display()))?;
    let mut out = Vec::new();
    for line in t.lines() {
        if line.starts_with('#') || line.trim().is_empty() {
            continue;
        }
        let c: Vec<&str> = line.trim_end_matches('\r').split('\t').collect();
        if c.len() < 5 {
            return Err(format!("{}: a line is not \"order, mod folder, DLL, fingerprint, path\": {line}", p.display()));
        }
        let order = c[0].parse().map_err(|_| format!("{}: bad order in {line}", p.display()))?;
        out.push(DllEdit { order, folder: c[1].into(), dll: c[2].into(), fingerprint: c[3].into(), key: c[4].to_ascii_lowercase(), steady: c.get(5) == Some(&"steady") });
    }
    Ok(out)
}

/// The fingerprint the game compares (runtime mods_dll.cpp dll_fingerprint): FNV-1a 64 over the DLL's bytes, 16 hex digits.
pub fn dll_fingerprint(bytes: &[u8]) -> String {
    let mut h: u64 = 0xcbf29ce484222325;
    for &b in bytes {
        h ^= b as u64;
        h = h.wrapping_mul(0x100000001b3);
    }
    format!("{h:016x}")
}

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
    /// Code mods' captured file edits that were left out of the merge, so the game runs them itself at each start on top of the
    /// merged file: (mod folder, file, why). Why: its mod.ini says `merge_tables = off`; the edit gave a different file on a second
    /// run; or the code mods' edits of the file build on each other.
    pub kept_live: Vec<(String, String, String)>,
}

/// The game's own RomFS from the dump: the update's folder first when the dump holds only its changed files ([fs] romfs_patch),
/// then the base ([fs] romfs). A file's original is the first copy found.
#[derive(Debug, Clone)]
pub struct Dump {
    pub roots: Vec<PathBuf>,
}

impl Dump {
    pub fn new(romfs: &Path, patch: Option<&Path>) -> Dump {
        Dump { roots: patch.into_iter().map(Path::to_path_buf).chain(std::iter::once(romfs.to_path_buf())).collect() }
    }
    pub fn one(romfs: &Path) -> Dump {
        Dump::new(romfs, None)
    }
    pub fn find(&self, rel: &str) -> Option<PathBuf> {
        self.roots.iter().find_map(|r| find_ci(r, rel))
    }
    /// The path as the dump spells it, or as given.
    pub fn spell(&self, rel: &str) -> String {
        self.roots
            .iter()
            .find_map(|r| find_ci(r, rel).and_then(|q| q.strip_prefix(r).ok().map(|x| x.to_string_lossy().replace('\\', "/"))))
            .unwrap_or_else(|| rel.to_string())
    }
}

/// A part's switch in the mod's mod.ini (`romfs = on|off`, `exefs = on|off`), as the runtime reads it: missing means on.
/// An emulator never reads mod.ini; its own list of switched-off mods turns the whole mod off (`host`).
pub fn part_on(dir: &Path, part: &str) -> bool {
    if crate::host::is_off(dir) && !part.eq_ignore_ascii_case("merge_tables") {
        return false;
    }
    if !crate::host::reads_mod_ini() {
        return true;
    }
    let Ok(b) = fs::read(dir.join("mod.ini")) else { return true };
    let mut on = true;
    for line in String::from_utf8_lossy(&b).trim_start_matches('\u{feff}').lines() {
        let line = line.split(['#', ';']).next().unwrap_or("");
        let Some((k, v)) = line.split_once('=') else { continue };
        if k.trim().eq_ignore_ascii_case(part) {
            on = !matches!(v.trim().to_ascii_lowercase().as_str(), "off" | "0" | "false" | "no");
        }
    }
    on
}

/// True when two copies of a table hold the same rows in each row list, whatever their order (row counters left out). Tables
/// without row lists are compared as written.
fn same_rows(a: &Table, b: &Table) -> bool {
    let (va, vb) = (crate::rows::View::new(a), crate::rows::View::new(b));
    let (la, lb) = (va.row_lists(crate::write::MIN_ROWS), vb.row_lists(crate::write::MIN_ROWS));
    if la.is_empty() && lb.is_empty() {
        return a.write() == b.write();
    }
    if la.len() != lb.len() {
        return false;
    }
    la.iter().zip(&lb).all(|(x, y)| {
        if x.stride != y.stride || x.count != y.count {
            return false;
        }
        let mut skip = va.counter_fields(x);
        for k in vb.counter_fields(y) {
            if !skip.contains(&k) {
                skip.push(k);
            }
        }
        skip.sort();
        let mut ha: Vec<u64> = (0..x.count).map(|i| va.row_hash(x.row_at(i), x.stride, 2, &skip)).collect();
        let mut hb: Vec<u64> = (0..y.count).map(|i| vb.row_hash(y.row_at(i), y.stride, 2, &skip)).collect();
        ha.sort();
        hb.sort();
        ha == hb
    })
}

/// A code mod's `merge_tables = off` in its mod.ini: its table edits are never put into the merged mod, the game runs them at each
/// start as without a merge (for a mod whose edits differ from start to start, or depend on other mods' rows). Its hooks and
/// patches are still part of the code report. Missing means on.
pub fn merge_tables_on(dir: &Path) -> bool {
    part_on(dir, "merge_tables")
}

/// The folder of the mod a capture list names (the runtime writes the mod folder's own name).
fn mod_dir_named(mods_root: &Path, folder: &str) -> Option<PathBuf> {
    find_mods(mods_root).into_iter().find(|(n, d)| n.eq_ignore_ascii_case(folder) || d.file_name().is_some_and(|f| f.to_string_lossy().eq_ignore_ascii_case(folder))).map(|(_, d)| d)
}

fn romfs_on(dir: &Path) -> bool {
    part_on(dir, "romfs")
}

/// What a merge was made from, written into the merged mod as `merge_inputs.txt`; `refresh` makes the merge again when it differs.
/// One line per fact, sorted: each mod's romfs / exefs switches; each RomFS file of each mod that is on (size and time, not the
/// bytes: a pack can hold gigabytes); for each code mod that is on, a fingerprint over every file of its exefs/ (the DLL and its
/// settings files) and the small files beside its mod.ini (settings, whatever their type; not logs), so switching a DLL off,
/// updating it or changing its settings all count; a merged file's copies by content;
/// the dump's copy of each file that was merged.
pub fn merge_state(dump_romfs: &Dump, mods_root: &Path, out_name: &str, merged: &[String]) -> Vec<String> {
    let mut out = Vec::new();
    let meta = |p: &Path| -> String {
        fs::metadata(p)
            .map(|m| {
                let t = m.modified().ok().and_then(|t| t.duration_since(std::time::UNIX_EPOCH).ok()).map(|d| d.as_secs()).unwrap_or(0);
                format!("{} {}", m.len(), t)
            })
            .unwrap_or_else(|_| "missing".into())
    };
    for (name, d) in find_mods(mods_root) {
        // (a merged mod under another name is never an input: it holds the other mods' rows already)
        if name == out_name || d.join(MARKER).is_file() {
            continue;
        }
        let (r, e) = (part_on(&d, "romfs"), part_on(&d, "exefs"));
        out.push(format!("mod\t{name}\tromfs={}\texefs={}", if r { "on" } else { "off" }, if e { "on" } else { "off" }));
        if r && d.join("romfs").is_dir() {
            let mut files = Vec::new();
            files_below(&d.join("romfs"), "", &mut files);
            for f in files {
                // a file that is merged is compared by what it holds (a copy tool can keep size and time); the rest, which can be
                // gigabytes of models and sound, by size and time
                let p = d.join("romfs").join(&f);
                let what = if merged.iter().any(|m| m.eq_ignore_ascii_case(&f)) { fs::read(&p).map(|b| format!("content {}", dll_fingerprint(&b))).unwrap_or_else(|_| "missing".into()) } else { meta(&p) };
                out.push(format!("file\t{name}\t{f}\t{what}"));
            }
        }
        let ex = d.join("exefs");
        if e && ex.is_dir() {
            let mut files = Vec::new();
            files_below(&ex, "", &mut files);
            if files.iter().any(|f| f.to_ascii_lowercase().ends_with(".dll")) {
                files.sort();
                let mut all = Vec::new();
                for f in &files {
                    all.extend_from_slice(f.as_bytes());
                    all.extend(fs::read(ex.join(f)).unwrap_or_default());
                }
                if let Ok(rd) = fs::read_dir(&d) {
                    // the settings files beside mod.ini, whatever they are called (ini, json, txt, cfg...): any small file but a log
                    let mut inis: Vec<PathBuf> = rd
                        .flatten()
                        .map(|x| x.path())
                        .filter(|p| p.is_file() && !p.extension().is_some_and(|x| x.eq_ignore_ascii_case("log")) && fs::metadata(p).map(|m| m.len() <= 1 << 20).unwrap_or(false))
                        .collect();
                    inis.sort();
                    for p in inis {
                        all.extend(fs::read(&p).unwrap_or_default());
                    }
                }
                out.push(format!("code\t{name}\t{}", dll_fingerprint(&all)));
            }
        }
    }
    for f in merged {
        out.push(format!("dump\t{f}\t{}", dump_romfs.find(f).map(|p| meta(&p)).unwrap_or_else(|| "missing".into())));
    }
    out.sort();
    out
}

/// Written into the merged mod: what it was made from, and the picks it used.
pub const INPUTS: &str = "merge_inputs.txt";
pub const PICKS: &str = "picks.tsv";

/// None when the merged mod `out_name` was made from the mods as they are now; else what changed, in words. A folder without a
/// record (never merged, or made before records) counts as changed.
pub fn changed_since_merge(dump_romfs: &Dump, mods_root: &Path, out_name: &str) -> Option<String> {
    let out_root = mods_root.join(out_name);
    let Ok(old) = fs::read_to_string(out_root.join(INPUTS)) else { return Some("no record of what the merge was made from".into()) };
    let old: Vec<&str> = old.lines().filter(|l| !l.starts_with('#') && !l.starts_with("capture\t")).collect();
    let merged: Vec<String> = old.iter().filter_map(|l| l.strip_prefix("dump\t")).map(|l| l.split('\t').next().unwrap_or("").to_string()).collect();
    let now = merge_state(dump_romfs, mods_root, out_name, &merged);
    let now_set: std::collections::BTreeSet<&str> = now.iter().map(String::as_str).collect();
    let old_set: std::collections::BTreeSet<&str> = old.iter().copied().collect();
    let say = |l: &str, gone: bool| -> String {
        let c: Vec<&str> = l.split('\t').collect();
        match (c[0], gone) {
            ("mod", true) => format!("{} was switched or removed", c[1]),
            ("mod", false) => format!("{} was added or switched ({}, {})", c[1], c.get(2).unwrap_or(&""), c.get(3).unwrap_or(&"")),
            ("code", _) => format!("{}'s code mod or its settings changed", c[1]),
            ("file", _) => format!("{}'s file {} changed", c[1], c.get(2).unwrap_or(&"")),
            ("dump", _) => format!("the game's {} changed", c[1]),
            _ => l.to_string(),
        }
    };
    if let Some(l) = old_set.difference(&now_set).next() {
        return Some(say(l, true));
    }
    now_set.difference(&old_set).next().map(|l| say(l, false))
}

/// A pick a merged mod was made with. A pick is between the merge so far and one mod (`incoming`, the B side): it is used again
/// only for that mod, so switching a mod off never hands its pick to another mod. `index` (the row's number in the game's own
/// list) tells two rows with one name apart. Both are None in a picks file written before they were recorded.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct SavedPick {
    pub path: String,
    pub row: String,
    pub pick: Pick,
    pub incoming: Option<String>,
    pub index: Option<usize>,
}

impl SavedPick {
    pub fn fits(&self, path: &str, row: &str, index: usize, incoming: &str) -> bool {
        self.path.eq_ignore_ascii_case(path)
            && self.row == row
            && self.incoming.as_deref().map_or(true, |m| m == incoming)
            && self.index.map_or(true, |i| i == index)
    }
}

pub fn read_picks(out_root: &Path) -> Vec<SavedPick> {
    let Ok(t) = fs::read_to_string(out_root.join(PICKS)) else { return Vec::new() };
    t.lines()
        .filter(|l| !l.starts_with('#'))
        .filter_map(|l| {
            let c: Vec<&str> = l.trim_end_matches('\r').split('\t').collect();
            let pick = match *c.get(2)? {
                "a" => Pick::A,
                "b" => Pick::B,
                "both" => Pick::Both,
                _ => return None,
            };
            Some(SavedPick { path: c[0].to_string(), row: c[1].to_string(), pick, incoming: c.get(3).map(|m| m.to_string()), index: c.get(4).and_then(|i| i.parse().ok()) })
        })
        .collect()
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
/// `pick(path, row name, row number, incoming mod)` answers a conflict between the merge so far (A: the mods ahead in the load
/// order) and the mod merged in at that step (B, named as the report names it); None keeps the winner's version.
pub fn merge_folder(
    dump_romfs: &Dump,
    mods_root: &Path,
    out_name: &str,
    first_wins: bool,
    write: bool,
    dll_edits: Option<&Path>,
    pick: &dyn Fn(&str, &str, usize, &str) -> Option<Pick>,
) -> Result<FolderReport, String> {
    let mut mods: Vec<(String, PathBuf)> =
        find_mods(mods_root).into_iter().filter(|(n, d)| n != out_name && !d.join(MARKER).is_file() && d.join("romfs").is_dir() && romfs_on(d)).collect();
    // fefw-recomp and EmblemWeave sort the whole folder path (title folder included); the others the mod's own name
    let key = |n: &str| -> String { if crate::host::fefw_family() { n.to_string() } else { order_name(n).to_string() } };
    mods.sort_by(|a, b| crate::host::order(&key(&a.0), &key(&b.0)));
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
            // if this merge stops part-way: the game must run every DLL edit itself again (no list), and the next refresh must see a
            // changed record (not a missing one, which is taken as an older merge and only recorded)
            let _ = fs::remove_file(out_root.join(DLL_EDITS));
            fs::write(out_root.join(INPUTS), "# merge stopped part-way\nincomplete\n").map_err(|e| e.to_string())?;
            fs::remove_dir_all(out_root.join("romfs")).or_else(|e| if e.kind() == std::io::ErrorKind::NotFound { Ok(()) } else { Err(e) }).map_err(|e| e.to_string())?;
        }
    }
    // code mods' edits from a capture run: each is one more copy of its file, ahead of the data mods (the game runs them on top), the
    // last edit first (each edit sees the one before it)
    let dlls = match dll_edits {
        Some(d) => {
            // a capture folder inside the mods folder would be laid by the game as a mod too, and its rows added twice
            if let (Ok(c), Ok(m)) = (d.canonicalize(), mods_root.canonicalize()) {
                if c.starts_with(&m) {
                    return Err(format!("{} is inside the mods folder: capture code mods' edits somewhere else", d.display()));
                }
            }
            // each row needs its copy (<folder>/<mod folder>/<DLL>/romfs/<path>)
            let all: Vec<DllEdit> = read_dll_edits(d)?.into_iter().filter(|e| e.copy(d).is_some()).collect();
            // Per file: the edits go into the merge only when they were checked. Each edit must have given the same file twice,
            // and where two or more code mods edit the file, running them one after the other as the game does
            // (<capture>/_together) must give the rows that our own merge of the single copies gives: otherwise the edits build on
            // each other (one mod looks for a row another adds) and all stay with the game. A mod that says merge_tables = off
            // is part of that check (the game ran it too) and is then left out.
            let mut wants: BTreeMap<String, bool> = BTreeMap::new();
            let mut keep = Vec::new();
            let mut files: Vec<String> = all.iter().map(|e| e.key.clone()).collect();
            files.sort();
            files.dedup();
            for key in files {
                let mut of: Vec<&DllEdit> = all.iter().filter(|e| e.key == key).collect();
                of.sort_by(|a, b| b.order.cmp(&a.order));
                let mut live_all: Option<&str> = None;
                if of.iter().any(|e| !e.steady) {
                    if of.len() > 1 {
                        live_all = Some("another code mod's edit of this file changes from run to run, so they could not be checked together");
                    }
                } else if of.len() > 1 {
                    let rel = key.trim_start_matches('/');
                    let read = |p: &Path| fs::read(p).ok().and_then(|b| Table::read(&b).ok());
                    let together = find_ci(&d.join("_together").join("romfs"), rel).and_then(|p| read(&p));
                    let base = dump_romfs.find(rel).and_then(|p| read(&p));
                    let copies: Option<Vec<Table>> = of.iter().map(|e| e.copy(d).and_then(|p| read(&p))).collect();
                    live_all = match (base, together, copies) {
                        (Some(base), Some(tg), Some(copies)) => {
                            let mut acc = Some(copies[0].clone());
                            for t in &copies[1..] {
                                acc = acc.and_then(|a| Table::read(&merge_two(&base, &a, t, &|_, _| None).0.write()).ok());
                            }
                            match acc {
                                Some(a) if same_rows(&a, &tg) => None,
                                _ => Some("the code mods' edits of this file build on each other"),
                            }
                        }
                        // not a table, or no copy of the edits run together (a capture by an older game build)
                        _ => Some("the code mods' edits of this file could not be checked together"),
                    };
                }
                for e in all.iter().filter(|e| e.key == key) {
                    let wanted = *wants.entry(e.folder.to_ascii_lowercase()).or_insert_with(|| mod_dir_named(mods_root, &e.folder).map_or(true, |m| merge_tables_on(&m)));
                    let why = if !wanted {
                        Some("its mod.ini says merge_tables = off")
                    } else if !e.steady {
                        Some("its edit gave a different file on a second run (random or changing values), or was not checked")
                    } else {
                        live_all
                    };
                    match why {
                        Some(w) => rep.kept_live.push((e.folder.clone(), e.key.clone(), w.into())),
                        None => keep.push(e.clone()),
                    }
                }
            }
            keep
        }
        None => Vec::new(),
    };
    for e in &dlls {
        let rel = e.key.trim_start_matches('/');
        {
            let lower = rel.to_ascii_lowercase();
            if !by_path.contains_key(&lower) {
                // spell the path as the game does when the dump has it
                let spelled = dump_romfs.spell(rel);
                by_path.insert(lower.clone(), (spelled, Vec::new()));
            }
        }
    }
    let mut absorbed: Vec<String> = Vec::new();
    for (lower, (path, idx)) in by_path {
        let mut file_dlls: Vec<&DllEdit> = dlls.iter().filter(|e| e.key.trim_start_matches('/').eq_ignore_ascii_case(&lower)).collect();
        file_dlls.sort_by(|a, b| b.order.cmp(&a.order));
        if idx.len() + file_dlls.len() < 2 {
            continue;
        }
        // (two DLLs of one mod are told apart by their file names, so a pick belongs to one of them)
        let mut names: Vec<String> = file_dlls
            .iter()
            .map(|e| if file_dlls.iter().filter(|x| x.folder == e.folder).count() > 1 { format!("{}/{} (DLL)", e.folder, e.dll) } else { format!("{} (DLL)", e.folder) })
            .collect();
        let mut copies: Vec<PathBuf> = file_dlls.iter().map(|e| e.copy(dll_edits.unwrap()).unwrap()).collect();
        names.extend(idx.iter().map(|&i| mods[i].0.clone()));
        copies.extend(idx.iter().map(|&i| find_ci(&mods[i].1.join("romfs"), &path).unwrap()));
        // not merged: the winning data mod's file (or the game's), with every DLL edit run on top at start as before
        let used = idx.first().map(|&i| mods[i].0.clone()).unwrap_or_else(|| "the game".into())
            + if file_dlls.is_empty() { "" } else { " (code mods' edits on top)" };
        let whole = |why: String| FileClash { path: path.clone(), mods: names.clone(), outcome: Outcome::WholeFile { why, used: used.clone() } };
        let read = |p: &Path| fs::read(p).ok().and_then(|b| Table::read(&b).ok());
        let Some(base) = dump_romfs.find(&path).and_then(|p| read(&p)) else {
            let why = if dump_romfs.find(&path).is_some() { "not a data table" } else { "not in the game (added by the mods)" };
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
            let (m, r) = merge_two(&base, &acc, t, &|row: &str, x: usize| pick(&path, row, x, &names[k]));
            acc = Table::read(&m.write()).map_err(|e| format!("{path}: the merged table does not read back: {e}"))?;
            steps.push((names[k].clone(), r.conflicts));
        }
        if write {
            let dst = out_root.join("romfs").join(&path);
            fs::create_dir_all(dst.parent().unwrap()).map_err(|e| e.to_string())?;
            if !out_root.join(MARKER).is_file() {
                // a first merge that stops part-way must still be known as ours (cleared next time) and as not finished (the
                // game leaves it out), never laid as a plain mod with rows the code mods add again
                fs::write(out_root.join(INPUTS), "# merge stopped part-way\nincomplete\n").map_err(|e| e.to_string())?;
                fs::write(out_root.join(MARKER), "Made by Fateloom (not finished).\n").map_err(|e| e.to_string())?;
            }
            fs::write(&dst, acc.write()).map_err(|e| format!("{}: {e}", dst.display()))?;
            rep.written.push(dst);
            // the game skips these DLL edits of this file from now on: the merged copy holds them
            for e in &file_dlls {
                absorbed.push(format!("{}\t{}\t{}\t{}\n", e.folder, e.dll, e.key, e.fingerprint));
            }
        }
        rep.files.push(FileClash { path, mods: names, outcome: Outcome::Merged { steps } });
    }
    if write && !rep.written.is_empty() {
        let mut note = String::from("Made by Fateloom from these mods' RomFS clashes (winner first). Run it again after changing your mods.\n");
        for f in &rep.files {
            note += &format!("{}: {}\n", f.path, f.mods.join(", "));
        }
        fs::write(out_root.join(MARKER), note).map_err(|e| e.to_string())?;
    }
    if write && out_root.join(MARKER).is_file() {
        let merged: Vec<String> = rep.files.iter().filter(|f| matches!(f.outcome, Outcome::Merged { .. })).map(|f| f.path.clone()).collect();
        write_inputs(dump_romfs, mods_root, out_name, &merged, if dll_edits.is_some() { "yes" } else { "no" })?;
        let mut picks = String::from("# Picks this merge used, kept when it is made again (file, row, a|b|both, the mod that was B, the row's number in the game's list)\n");
        for f in &rep.files {
            if let Outcome::Merged { steps } = &f.outcome {
                for (incoming, cs) in steps {
                    for c in cs {
                        if let Some(w) = c.picked {
                            let w = match w { Pick::A => "a", Pick::B => "b", Pick::Both => "both" };
                            picks += &format!("{}\t{}\t{w}\t{incoming}\t{}\n", f.path, c.row, c.index);
                        }
                    }
                }
            }
        }
        fs::write(out_root.join(PICKS), picks).map_err(|e| e.to_string())?;
        let list = out_root.join(DLL_EDITS);
        if absorbed.is_empty() {
            let _ = fs::remove_file(&list);
        } else {
            let text = format!("# Code mods' file edits this merged mod already holds: the game skips them (mod folder, DLL, file, DLL fingerprint)\n{}", absorbed.concat());
            fs::write(&list, text).map_err(|e| format!("{}: {e}", list.display()))?;
        }
    }
    Ok(rep)
}

/// `capture`: "yes" when code mods' edits were captured for this merge, "no" when it was made without a capture run (refresh
/// with the game's exe then captures once), "failed" when the capture run failed (not tried again until something changes).
fn write_inputs(dump_romfs: &Dump, mods_root: &Path, out_name: &str, merged: &[String], capture: &str) -> Result<(), String> {
    let state = merge_state(dump_romfs, mods_root, out_name, merged);
    let p = mods_root.join(out_name).join(INPUTS);
    fs::write(&p, format!("# What this merge was made from (Fateloom's refresh compares it)\n{}\ncapture\t{capture}\n", state.join("\n"))).map_err(|e| format!("{}: {e}", p.display()))
}

/// [fs] mod_priority was changed: a merged mod made under the other standard name would now lose every clash instead of winning
/// it. Renames it to `out_name` (its picks go with it) and marks it to be made again, since the winner of each default changed
/// too. Call it only when the priority is known (the game's ini, or the player said so), before `refresh`. True when renamed.
pub fn adopt_other_name(mods_root: &Path, out_name: &str) -> Result<bool, String> {
    const NAMES: [&str; 2] = ["00-Merged", "zz-Merged"];
    let out_root = mods_root.join(out_name);
    for other in NAMES {
        let old = mods_root.join(other);
        if other != out_name && NAMES.contains(&out_name) && old.join(MARKER).is_file() && !out_root.exists() {
            // marked first: a stop between the two steps leaves a merge the game does not use and refresh makes again
            fs::write(old.join(INPUTS), "# made under the other mod priority\nincomplete\n").map_err(|e| e.to_string())?;
            fs::rename(&old, &out_root).map_err(|e| format!("{}: {e}", old.display()))?;
            return Ok(true);
        }
    }
    Ok(false)
}

/// Put in a capture folder before the capture run: proof that it is ours, so a later refresh may empty it even when that run
/// stopped part-way (killed, crashed) and left copies but no list.
pub const CAPTURE_MARKER: &str = ".obelisk_capture";

/// What `refresh` did.
#[derive(Debug)]
pub enum Refresh {
    /// No merged mod in the mods folder: merging is the player's choice, so nothing is made.
    NoMerge,
    UpToDate,
    /// Made again: why, whether code mods' edits were captured for it, and the report.
    /// `capture_failed`: capturing code mods' edits failed, so the merge was made from the data mods alone and the game runs the code
    /// mods' edits itself, as without a merge.
    Remade { why: String, captured: bool, capture_failed: Option<String>, report: FolderReport },
    /// A merged mod made before merges kept a record: its record is written from the mods as they are now and it is not made again
    /// (it has no saved picks, so making it again would lose the picks it was made with).
    Recorded,
}

/// Before Play: makes the merged mod again when the mods changed since it was made (a mod or a DLL switched off in mod.ini, a DLL
/// or its settings updated, a file changed). With `exe` (ObeliskChamber.exe) and code mods that are on, their edits are captured
/// first into `capture_dir` (`--capture-edits`, which must be outside the mods folder; it is emptied first), running the exe in
/// `run_dir` (the folder the game runs in: its ObeliskChamber.ini says which mods and RomFS). The picks the last merge used are
/// used again.
pub fn refresh(dump_romfs: &Dump, mods_root: &Path, out_name: &str, first_wins: bool, exe: Option<(&Path, &Path)>, capture_dir: &Path) -> Result<Refresh, String> {
    let out_root = mods_root.join(out_name);
    if !out_root.join(MARKER).is_file() {
        return Ok(Refresh::NoMerge);
    }
    if !out_root.join(INPUTS).is_file() {
        let mut merged = Vec::new();
        files_below(&out_root.join("romfs"), "", &mut merged);
        write_inputs(dump_romfs, mods_root, out_name, &merged, "yes")?;
        return Ok(Refresh::Recorded);
    }
    // never empty a folder inside the mods folder (a mod's own folder could pass the checks below)
    let inside = |d: &Path| matches!((d.canonicalize(), mods_root.canonicalize()), (Ok(c), Ok(m)) if c.starts_with(&m));
    if inside(capture_dir) {
        return Err(format!("{} is inside the mods folder: capture code mods' edits somewhere else", capture_dir.display()));
    }
    let never_captured = fs::read_to_string(out_root.join(INPUTS)).is_ok_and(|t| t.lines().any(|l| l == "capture\tno"));
    // capture only when a code mod that is on wants its table edits merged (merge_tables is not off in its mod.ini)
    let code_on = merge_state(dump_romfs, mods_root, out_name, &[])
        .iter()
        .filter_map(|l| l.strip_prefix("code\t"))
        .any(|l| mod_dir_named(mods_root, l.split('\t').next().unwrap_or("")).map_or(true, |d| merge_tables_on(&d)));
    let why = match changed_since_merge(dump_romfs, mods_root, out_name) {
        Some(w) => w,
        // a merge made by hand without a capture run: the code mods' edits are captured for it once the game's exe is known
        None if never_captured && code_on && exe.is_some() => "code mods' edits were not captured for it yet".to_string(),
        None => return Ok(Refresh::UpToDate),
    };
    let mut captured = false;
    let mut capture_failed = None;
    if let (true, Some((exe, run_dir))) = (code_on, exe) {
        match capture(exe, run_dir, capture_dir) {
            Ok(()) => captured = true,
            Err(e) => capture_failed = Some(e),
        }
    }
    let picks = read_picks(&out_root);
    let pick = |path: &str, row: &str, index: usize, incoming: &str| picks.iter().rev().find(|p| p.fits(path, row, index, incoming)).map(|p| p.pick);
    let report = merge_folder(dump_romfs, mods_root, out_name, first_wins, true, if captured { Some(capture_dir) } else { None }, &pick)?;
    if out_root.join(INPUTS).is_file() {
        // a pick that found nothing to answer this time (its mod is off, a capture failed) is kept for when its mod is back
        let now = read_picks(&out_root);
        let mut text = String::new();
        for p in picks.iter().filter(|p| !now.iter().any(|n| n.path.eq_ignore_ascii_case(&p.path) && n.row == p.row && n.incoming == p.incoming && n.index == p.index)) {
            if let (Some(m), Some(i)) = (&p.incoming, p.index) {
                let w = match p.pick { Pick::A => "a", Pick::B => "b", Pick::Both => "both" };
                text += &format!("{}\t{}\t{w}\t{m}\t{i}\n", p.path, p.row);
            }
        }
        if !text.is_empty() {
            let mut all = fs::read_to_string(out_root.join(PICKS)).unwrap_or_default();
            all += &text;
            fs::write(out_root.join(PICKS), all).map_err(|e| e.to_string())?;
        }
        if capture_failed.is_some() {
            let t = fs::read_to_string(out_root.join(INPUTS)).unwrap_or_default().replace("capture\tno\n", "capture\tfailed\n");
            fs::write(out_root.join(INPUTS), t).map_err(|e| e.to_string())?;
        }
    }
    Ok(Refresh::Remade { why, captured, capture_failed, report })
}

/// Runs `exe --capture-edits capture_dir` in `run_dir`, emptying the folder first when it is ours (marker, list, or empty).
pub fn capture(exe: &Path, run_dir: &Path, capture_dir: &Path) -> Result<(), String> {
    if capture_dir.exists() {
        let ours = capture_dir.join(CAPTURE_MARKER).is_file()
            || capture_dir.join(DLL_EDITS).is_file()
            || fs::read_dir(capture_dir).map(|mut d| d.next().is_none()).unwrap_or(false);
        if !ours {
            return Err(format!("{} is not empty and holds no capture: choose another folder", capture_dir.display()));
        }
        fs::remove_dir_all(capture_dir).map_err(|e| format!("{}: {e}", capture_dir.display()))?;
    }
    fs::create_dir_all(capture_dir).map_err(|e| format!("{}: {e}", capture_dir.display()))?;
    fs::write(capture_dir.join(CAPTURE_MARKER), "Code mods' file edits captured by ObeliskChamber --capture-edits for obelisk-modmerge; emptied before each capture.\n")
        .map_err(|e| format!("{}: {e}", capture_dir.display()))?;
    let mut child = std::process::Command::new(exe)
        .arg("--capture-edits")
        .arg(capture_dir)
        .current_dir(run_dir)
        .spawn()
        .map_err(|e| format!("{}: {e}", exe.display()))?;
    let t0 = std::time::Instant::now();
    let status = loop {
        if let Some(st) = child.try_wait().map_err(|e| e.to_string())? {
            break st;
        }
        if t0.elapsed() > std::time::Duration::from_secs(120) {
            let _ = child.kill();
            let _ = child.wait();
            return Err("the game did not finish capturing code mods' edits within 2 minutes (see capture_edits.log)".into());
        }
        std::thread::sleep(std::time::Duration::from_millis(200));
    };
    if !status.success() {
        return Err(format!("capturing code mods' edits failed ({status}; see capture_edits.log)"));
    }
    if !capture_dir.join(DLL_EDITS).is_file() {
        return Err("the capture run wrote no list of edits (see capture_edits.log)".into());
    }
    Ok(())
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
        let rep = merge_folder(&Dump::one(&dump), &mods, "00-Merged", true, true, None, &|_, _, _, _| None).unwrap();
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
        merge_folder(&Dump::one(&dump), &mods, "00-Merged", true, true, None, &|_, _, _, _| None).unwrap();
        fs::create_dir_all(mods.join("Mine/romfs")).unwrap();
        assert!(merge_folder(&Dump::one(&dump), &mods, "Mine", true, true, None, &|_, _, _, _| None).is_err());
        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn dll_edits_merge_ahead_of_data_mods_and_are_listed_for_the_game() {
        assert_eq!(dll_fingerprint(b"a"), "af63dc4c8601ec8c");
        let dir = std::env::temp_dir().join(format!("obmm_dll_{}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        let (dump, mods, cap) = (dir.join("romfs"), dir.join("mods"), dir.join("capture"));
        let v = [(1, "A", 7), (2, "B", 3), (3, "C", 9), (4, "D", 1), (5, "E", 4)];
        let put = |p: PathBuf, b: Vec<u8>| {
            fs::create_dir_all(p.parent().unwrap()).unwrap();
            fs::write(p, b).unwrap();
        };
        put(dump.join("GameData/T.bin"), row_table(&v).write());
        // a data mod adds N1 after A and sets D to 2; two DLLs (run in this order) add rows, the second also sets D to 5
        put(mods.join("Data mod/romfs/GameData/T.bin"), row_table(&[v[0], (9, "N1", 5), v[1], v[2], (4, "D", 2), v[4]]).write());
        put(cap.join("Pegasus/Pegasus.dll/romfs/gamedata/t.bin"), row_table(&[v[0], v[1], v[2], (8, "P1", 6), v[3], v[4]]).write());
        put(cap.join("Classes/Classes.dll/romfs/gamedata/t.bin"), row_table(&[v[0], v[1], v[2], (4, "D", 5), (7, "K1", 1), v[4]]).write());
        put(cap.join(DLL_EDITS), b"# list\n0\tPegasus\tPegasus.dll\t0011223344556677\t/gamedata/t.bin\tsteady\n1\tClasses\tClasses.dll\t8899aabbccddeeff\t/gamedata/t.bin\tsteady\n".to_vec());
        // run one after the other the two edits give what each gives alone, put together
        put(cap.join("_together/romfs/gamedata/t.bin"), row_table(&[v[0], v[1], v[2], (8, "P1", 6), (4, "D", 5), (7, "K1", 1), v[4]]).write());
        let rep = merge_folder(&Dump::one(&dump), &mods, "00-Merged", true, true, Some(&cap), &|_, _, _, _| None).unwrap();
        assert_eq!(rep.files.len(), 1);
        let f = &rep.files[0];
        // the last DLL edit first, then the earlier one, then the data mods
        assert_eq!(f.mods, vec!["Classes (DLL)", "Pegasus (DLL)", "Data mod"]);
        let Outcome::Merged { steps } = &f.outcome else { panic!("{:?}", f.outcome) };
        // D changed by Classes (5) and the data mod (2): Classes wins by default
        assert_eq!(steps.iter().map(|(_, c)| c.len()).sum::<usize>(), 1);
        let merged = Table::read(&fs::read(&rep.written[0]).unwrap()).unwrap();
        let vm = crate::rows::View::new(&merged);
        let l = vm.row_list_at(0, 4).unwrap();
        let names: Vec<String> = (0..l.count).map(|i| vm.row_name(l.row_at(i), l.stride)).collect();
        assert_eq!(names, vec!["A", "N1", "B", "C", "P1", "D", "K1", "E"]);
        let list = fs::read_to_string(mods.join("00-Merged").join(DLL_EDITS)).unwrap();
        // a capture folder inside the mods folder is refused
        assert!(merge_folder(&Dump::one(&dump), &mods, "00-Merged", true, false, Some(&mods), &|_, _, _, _| None).is_err());
        assert!(list.contains("Classes\tClasses.dll\t/gamedata/t.bin\t8899aabbccddeeff"));
        assert!(list.contains("Pegasus\tPegasus.dll\t/gamedata/t.bin\t0011223344556677"));
        // a code mod that says merge_tables = off is left out: its rows are not in the merged file and the game is not told to skip it
        put(mods.join("Classes/exefs/Classes.dll"), b"MZ".to_vec());
        put(mods.join("Classes/mod.ini"), b"merge_tables = off\n".to_vec());
        let rep = merge_folder(&Dump::one(&dump), &mods, "00-Merged", true, true, Some(&cap), &|_, _, _, _| None).unwrap();
        assert_eq!(rep.files[0].mods, vec!["Pegasus (DLL)", "Data mod"]);
        assert_eq!(rep.kept_live, vec![("Classes".to_string(), "/gamedata/t.bin".to_string(), "its mod.ini says merge_tables = off".to_string())]);
        let list = fs::read_to_string(mods.join("00-Merged").join(DLL_EDITS)).unwrap();
        assert!(list.contains("Pegasus") && !list.contains("Classes"));
        let _ = fs::remove_dir_all(&dir);
    }


    #[test]
    fn switching_a_mod_off_is_seen_and_refresh_keeps_the_picks() {
        let dir = std::env::temp_dir().join(format!("obmm_refresh_{}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        let (dump, mods) = (dir.join("romfs"), dir.join("mods"));
        let v = [(1, "A", 7), (2, "B", 3), (3, "C", 9), (4, "D", 1), (5, "E", 4)];
        let put = |p: PathBuf, b: Vec<u8>| {
            fs::create_dir_all(p.parent().unwrap()).unwrap();
            fs::write(p, b).unwrap();
        };
        put(dump.join("GameData/T.bin"), row_table(&v).write());
        put(mods.join("M1/romfs/GameData/T.bin"), row_table(&[v[0], (2, "B", 5), v[2], v[3], v[4]]).write());
        put(mods.join("M2/romfs/GameData/T.bin"), row_table(&[v[0], (2, "B", 6), v[2], v[3], (6, "N2", 1), v[4]]).write());
        put(mods.join("M3/romfs/GameData/T.bin"), row_table(&[v[0], v[1], v[2], (7, "N3", 2), v[3], v[4]]).write());
        // a DLL-only mod: its exefs (DLL + settings) is part of the record
        put(mods.join("Code/exefs/Code.dll"), b"MZ1".to_vec());
        put(mods.join("Code/exefs/Code.ini"), b"feature = on".to_vec());
        let rep = merge_folder(&Dump::one(&dump), &mods, "00-Merged", true, true, None, &|_, _, _, _| Some(Pick::B)).unwrap();
        assert_eq!(rep.written.len(), 1);
        assert_eq!(changed_since_merge(&Dump::one(&dump), &mods, "00-Merged"), None);
        let none = Path::new("/nonexistent-capture");
        assert!(matches!(refresh(&Dump::one(&dump), &mods, "00-Merged", true, None, none).unwrap(), Refresh::UpToDate));
        // the DLL's own settings change
        put(mods.join("Code/exefs/Code.ini"), b"feature = off".to_vec());
        assert!(changed_since_merge(&Dump::one(&dump), &mods, "00-Merged").unwrap().contains("Code"));
        assert!(matches!(refresh(&Dump::one(&dump), &mods, "00-Merged", true, None, none).unwrap(), Refresh::Remade { .. }));
        // the DLL mod switched off in mod.ini
        put(mods.join("Code/mod.ini"), b"exefs = off\n".to_vec());
        assert!(changed_since_merge(&Dump::one(&dump), &mods, "00-Merged").unwrap().contains("Code"));
        // a data mod switched off: made again without it, the B pick still applied where it still means something
        put(mods.join("M3/mod.ini"), b"romfs = off\n".to_vec());
        let Refresh::Remade { report, .. } = refresh(&Dump::one(&dump), &mods, "00-Merged", true, None, none).unwrap() else { panic!() };
        assert_eq!(report.files[0].mods, vec!["M1", "M2"]);
        let Outcome::Merged { steps } = &report.files[0].outcome else { panic!() };
        assert_eq!(steps[0].1[0].picked, Some(Pick::B));
        assert!(matches!(refresh(&Dump::one(&dump), &mods, "00-Merged", true, None, none).unwrap(), Refresh::UpToDate));
        // a merge made before records: recorded as it is, not made again (it has no saved picks to make it with)
        fs::remove_file(mods.join("00-Merged").join(INPUTS)).unwrap();
        let before = fs::read(&report.written[0]).unwrap();
        assert!(matches!(refresh(&Dump::one(&dump), &mods, "00-Merged", true, None, none).unwrap(), Refresh::Recorded));
        assert_eq!(fs::read(&report.written[0]).unwrap(), before);
        assert!(matches!(refresh(&Dump::one(&dump), &mods, "00-Merged", true, None, none).unwrap(), Refresh::UpToDate));
        // a capture folder inside the mods folder is refused before anything is emptied
        put(mods.join("M1/mod.ini"), b"romfs = on\n".to_vec());
        put(mods.join("Code/mod.ini"), b"exefs = on\n".to_vec());
        let fake_exe = dir.join("no-such.exe");
        assert!(refresh(&Dump::one(&dump), &mods, "00-Merged", true, Some((&fake_exe, &dir)), &mods.join("M1")).is_err());
        assert!(mods.join("M1/romfs/GameData/T.bin").is_file());
        // a capture that fails (no exe here) still makes the merge again, from the data mods alone
        let Refresh::Remade { captured, capture_failed, .. } = refresh(&Dump::one(&dump), &mods, "00-Merged", true, Some((&fake_exe, &dir)), &dir.join("cap")).unwrap() else { panic!() };
        assert!(!captured && capture_failed.is_some());
        assert!(dir.join("cap").join(CAPTURE_MARKER).is_file());
        // a folder left part-way by a stopped capture (copies, no list) is ours by its marker and emptied next time
        put(dir.join("cap/Code/Code.dll/romfs/x.bin"), b"half".to_vec());
        put(mods.join("Code/exefs/Code.ini"), b"feature = again".to_vec());
        let Refresh::Remade { capture_failed, .. } = refresh(&Dump::one(&dump), &mods, "00-Merged", true, Some((&fake_exe, &dir)), &dir.join("cap")).unwrap() else { panic!() };
        assert!(!capture_failed.unwrap().contains("choose another folder"));
        assert!(!dir.join("cap/Code").exists());
        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn unsteady_and_dependent_dll_edits_stay_with_the_game() {
        let dir = std::env::temp_dir().join(format!("obmm_live_{}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        let (dump, mods, cap) = (dir.join("romfs"), dir.join("mods"), dir.join("capture"));
        let v = [(1, "A", 7), (2, "B", 3), (3, "C", 9), (4, "D", 1), (5, "E", 4)];
        let put = |p: PathBuf, b: Vec<u8>| {
            fs::create_dir_all(p.parent().unwrap()).unwrap();
            fs::write(p, b).unwrap();
        };
        put(dump.join("GameData/T.bin"), row_table(&v).write());
        put(dump.join("GameData/U.bin"), row_table(&v).write());
        put(mods.join("Data mod/romfs/GameData/T.bin"), row_table(&[v[0], (9, "N1", 5), v[1], v[2], v[3], v[4]]).write());
        put(mods.join("Data mod/romfs/GameData/U.bin"), row_table(&[v[0], (9, "N1", 5), v[1], v[2], v[3], v[4]]).write());
        // T: Dice's edit changes from run to run; Steady's does not. U: X adds a row, Y alone adds nothing, but run after X it
        // changes X's row (it looks for it), so run together they give a row neither copy has
        put(cap.join("Dice/Dice.dll/romfs/gamedata/t.bin"), row_table(&[v[0], v[1], (3, "C", 77), v[3], v[4]]).write());
        put(cap.join("Steady/Steady.dll/romfs/gamedata/t.bin"), row_table(&[v[0], v[1], v[2], v[3], (5, "E", 8)]).write());
        put(cap.join("X/X.dll/romfs/gamedata/u.bin"), row_table(&[v[0], v[1], v[2], (8, "X1", 6), v[3], v[4]]).write());
        put(cap.join("Y/Y.dll/romfs/gamedata/u.bin"), row_table(&[v[0], v[1], v[2], v[3], (5, "E", 2)]).write());
        put(cap.join("_together/romfs/gamedata/u.bin"), row_table(&[v[0], v[1], v[2], (8, "X1", 99), v[3], (5, "E", 2)]).write());
        put(
            cap.join(DLL_EDITS),
            b"0\tDice\tDice.dll\t00\t/gamedata/t.bin\tchanges\n1\tSteady\tSteady.dll\t11\t/gamedata/t.bin\tsteady\n2\tX\tX.dll\t22\t/gamedata/u.bin\tsteady\n3\tY\tY.dll\t33\t/gamedata/u.bin\tsteady\n".to_vec(),
        );
        let rep = merge_folder(&Dump::one(&dump), &mods, "00-Merged", true, true, Some(&cap), &|_, _, _, _| None).unwrap();
        // T: with Dice in the file, Steady's edit cannot be checked against the two run together, so both stay with the game.
        // U: the edits build on each other. Only the data mod's copy of each file is left, so nothing is merged
        assert!(rep.files.is_empty());
        let live: Vec<(&str, &str)> = rep.kept_live.iter().map(|(m, f, _)| (m.as_str(), f.as_str())).collect();
        assert_eq!(live, vec![("Dice", "/gamedata/t.bin"), ("Steady", "/gamedata/t.bin"), ("X", "/gamedata/u.bin"), ("Y", "/gamedata/u.bin")]);
        assert!(rep.kept_live[1].2.contains("changes from run to run") && rep.kept_live[2].2.contains("build on each other"));
        assert!(!mods.join("00-Merged").join(DLL_EDITS).exists());
        // edits that do not build on each other pass the same check
        put(cap.join("_together/romfs/gamedata/u.bin"), row_table(&[v[0], v[1], v[2], (8, "X1", 6), v[3], (5, "E", 2)]).write());
        let rep = merge_folder(&Dump::one(&dump), &mods, "00-Merged", true, true, Some(&cap), &|_, _, _, _| None).unwrap();
        assert_eq!(rep.files.iter().find(|f| f.path.ends_with("U.bin")).unwrap().mods, vec!["Y (DLL)", "X (DLL)", "Data mod"]);
        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn a_pick_belongs_to_its_mod_and_a_priority_change_renames_the_merge() {
        let dir = std::env::temp_dir().join(format!("obmm_pickmod_{}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        let (dump, mods) = (dir.join("romfs"), dir.join("mods"));
        let v = [(1, "A", 7), (2, "B", 3), (3, "C", 9), (4, "D", 1), (5, "E", 4)];
        let put = |p: PathBuf, b: Vec<u8>| {
            fs::create_dir_all(p.parent().unwrap()).unwrap();
            fs::write(p, b).unwrap();
        };
        put(dump.join("GameData/T.bin"), row_table(&v).write());
        // all three change B; the player picks M2's version over M1's, and nothing for M3
        put(mods.join("M1/romfs/GameData/T.bin"), row_table(&[v[0], (2, "B", 5), v[2], v[3], v[4]]).write());
        put(mods.join("M2/romfs/GameData/T.bin"), row_table(&[v[0], (2, "B", 6), v[2], v[3], v[4]]).write());
        put(mods.join("M3/romfs/GameData/T.bin"), row_table(&[v[0], (2, "B", 8), v[2], v[3], v[4]]).write());
        let rep = merge_folder(&Dump::one(&dump), &mods, "00-Merged", true, true, None, &|_, _, _, m| (m == "M2").then_some(Pick::B)).unwrap();
        let value = |p: &Path| {
            let t = Table::read(&fs::read(p).unwrap()).unwrap();
            let vw = crate::rows::View::new(&t);
            let l = vw.row_list_at(0, 4).unwrap();
            crate::rows::tests::row_value(&t, l.row_at(1))
        };
        assert_eq!(value(&rep.written[0]), 6);
        let saved = read_picks(&mods.join("00-Merged"));
        assert_eq!(saved.len(), 1);
        assert_eq!((saved[0].incoming.as_deref(), saved[0].index), (Some("M2"), Some(1)));
        // M2 switched off: its pick is not handed to M3 (M1, the winner, keeps the row)
        put(mods.join("M2/mod.ini"), b"romfs = off\n".to_vec());
        let none = Path::new("/nonexistent-capture");
        let Refresh::Remade { report, .. } = refresh(&Dump::one(&dump), &mods, "00-Merged", true, None, none).unwrap() else { panic!() };
        assert_eq!(report.files[0].mods, vec!["M1", "M3"]);
        assert_eq!(value(&report.written[0]), 5);
        // the priority setting changed: the merged mod is found under its other name, renamed and made again (M3 now wins)
        assert!(matches!(refresh(&Dump::one(&dump), &mods, "zz-Merged", false, None, none).unwrap(), Refresh::NoMerge));
        assert!(adopt_other_name(&mods, "zz-Merged").unwrap());
        let Refresh::Remade { report, .. } = refresh(&Dump::one(&dump), &mods, "zz-Merged", false, None, none).unwrap() else { panic!() };
        // M2's pick found nothing to answer while M2 was off, and is still there for when it is back
        assert!(read_picks(&mods.join("zz-Merged")).iter().any(|p| p.incoming.as_deref() == Some("M2")));
        assert!(!mods.join("00-Merged").exists() && mods.join("zz-Merged").join(MARKER).is_file());
        assert_eq!(report.files[0].mods, vec!["M3", "M1"]);
        assert_eq!(value(&report.written[0]), 8);
        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn a_merge_that_stops_part_way_drops_its_dll_list_and_counts_as_changed() {
        let dir = std::env::temp_dir().join(format!("obmm_stop_{}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        let (dump, mods) = (dir.join("romfs"), dir.join("mods"));
        let v = [(1, "A", 7), (2, "B", 3), (3, "C", 9)];
        let put = |p: PathBuf, b: Vec<u8>| {
            fs::create_dir_all(p.parent().unwrap()).unwrap();
            fs::write(p, b).unwrap();
        };
        put(dump.join("GameData/T.bin"), row_table(&v).write());
        put(mods.join("M1/romfs/GameData/T.bin"), row_table(&[v[0], (2, "B", 5), v[2]]).write());
        put(mods.join("M2/romfs/GameData/T.bin"), row_table(&[v[0], v[1], (3, "C", 1)]).write());
        merge_folder(&Dump::one(&dump), &mods, "00-Merged", true, true, None, &|_, _, _, _| None).unwrap();
        put(mods.join("00-Merged").join(DLL_EDITS), b"Code\tCode.dll\t/gamedata/t.bin\t0\n".to_vec());
        // a capture folder that does not read stops the merge after the old merge was cleared
        assert!(merge_folder(&Dump::one(&dump), &mods, "00-Merged", true, true, Some(&dir.join("missing")), &|_, _, _, _| None).is_err());
        assert!(!mods.join("00-Merged").join(DLL_EDITS).exists());
        assert!(changed_since_merge(&Dump::one(&dump), &mods, "00-Merged").is_some());
        let _ = fs::remove_dir_all(&dir);
    }
}
