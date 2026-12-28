// SPDX-License-Identifier: GPL-3.0-or-later
//! Checks the player's own decrypted dump. Read-only: nothing here writes to the dump.
//!
//! Accepted layouts: a folder with `exefs/` and `romfs/` (one title version, e.g. the update), or a dump root with `base/`,
//! `updates/<version>/` or `patch/`, each holding `exefs/` and `romfs/`. A patch dump holds only what an update changed: its exefs has
//! `main` (and main.npdm) without the other modules, its romfs only the changed and added files. It is usable with a complete dump of
//! another supported build beside it, the base: the other modules come from the base's exefs (Set up checks that they hash to the
//! base build's values: game-build/release/fefw_build.py verify), and its romfs is laid over the base's ([fs] romfs_patch). The base
//! is looked for in the same folder, then in the folders the caller names (the Setup page's base game files, the install's
//! nup_dump, the folders beside the picked one). Of the usable candidates the one of the player's chosen build is used, else the
//! newest supported build.
//! Add-on content (DLC) the player dumped sits in `dlc/<16-hex-digit title id>/romfs` (or `dlc/<id>/<n>/romfs`) of that folder. The
//! runtime is pointed at that `dlc/` folder ([aoc] dir) and serves only what is there.

use serde::Serialize;
use std::fs;
use std::io::Read;
use std::path::{Path, PathBuf};

pub const EXEFS_FILES: [&str; 6] = ["main", "sdk", "subsdk0", "subsdk1", "subsdk2", "rtld"];

#[derive(Serialize, Clone)]
pub struct Check {
    pub label: String,
    pub ok: bool,
}

#[derive(Serialize, Clone)]
pub struct Candidate {
    /// "folder", "base", "update" or "patch"
    pub kind: String,
    pub version: String,
    pub path: String,
    pub exefs: String,
    pub romfs: String,
    pub ok: bool,
    pub checks: Vec<Check>,
    /// main's build ID (upper-case hex), when main is a decrypted NSO
    pub build: Option<String>,
    /// the supported version that build is ("131072", "1.2.0"), empty when it is none
    pub game_version: String,
    /// a patch dump: main without the other modules (they and the base romfs come from `base`)
    pub patch: bool,
    /// a patch dump's base: the complete candidate of another supported build it is used with
    pub base: Option<Box<Candidate>>,
}

#[derive(Serialize, Clone)]
pub struct DumpReport {
    pub path: String,
    pub exists: bool,
    pub errors: Vec<String>,
    pub candidates: Vec<Candidate>,
    pub chosen: Option<Candidate>,
    /// the folder's `dlc/`, when it holds at least one add-on
    pub dlc_dir: Option<String>,
    /// title ids of the add-ons found there (upper-case hex), sorted
    pub dlc: Vec<String>,
    /// the supported versions usable from this folder, (build ID, version), newest first: more than one lets the player pick
    pub versions: Vec<(String, String)>,
}

impl DumpReport {
    /// Settings can still explain an unsupported build when setup rejected every candidate.
    /// Leave the version unknown when the build cannot be read.
    pub fn scene_version(&self) -> Option<String> {
        if let Some(c) = &self.chosen {
            return Some(c.game_version.clone());
        }
        let readable = self.candidates.iter().any(|c| c.build.is_some());
        (readable && self.candidates.iter().all(|c| c.game_version.is_empty())).then(String::new)
    }
}

pub fn fwd(p: &Path) -> String {
    p.to_string_lossy().replace('\\', "/")
}

/// A path as ObeliskChamber.exe sees it. On Windows that is the path itself. On Linux ObeliskChamber.exe runs under Wine/Proton, where the host's `/`
/// is drive Z: (every Wine and Proton prefix maps it), so an absolute path becomes `Z:/...`; a relative one stays as it is.
pub fn game_path(p: &Path) -> String {
    let s = fwd(p);
    if cfg!(windows) || !s.starts_with('/') {
        s
    } else {
        format!("Z:{s}")
    }
}

/// The builds of main the recomp supports: `BUILDS = { '<40 hex>': '<version>', ... }` in recomp/games/fefw/config.py.
pub fn supported_builds(repo: &Path) -> Vec<(String, String)> {
    let text = fs::read_to_string(repo.join("recomp").join("games").join("fefw").join("config.py")).unwrap_or_default();
    let Some(start) = text.find("BUILDS") else { return vec![] };
    let body = &text[start..];
    let body = &body[..body.find('}').unwrap_or(body.len())];
    let mut out = Vec::new();
    for line in body.lines() {
        let q: Vec<&str> = line.split('\'').collect();
        if q.len() >= 4 && q[1].len() == 40 && q[1].chars().all(|c| c.is_ascii_hexdigit()) {
            out.push((q[1].to_uppercase(), q[3].to_string()));
        }
    }
    out
}

/// The supported builds in a release package's dump_hashes.json, oldest first: its `builds` list, or the one build of a file from
/// before it had one (0.4 and older).
pub fn hash_builds(v: &serde_json::Value) -> Vec<(String, String)> {
    let one = |e: &serde_json::Value| Some((e["main_build_id"].as_str()?.get(..40)?.to_uppercase(), e["version"].as_str()?.trim_start_matches("update ").to_string()));
    match v["builds"].as_array() {
        Some(list) => list.iter().filter_map(one).collect(),
        None => one(v).into_iter().collect(),
    }
}

/// Build id of an NSO (20 bytes at 0x40), upper-case hex; None if the file is missing, short or not a decrypted NSO.
fn build_id(main: &Path) -> Option<String> {
    let mut h = [0u8; 0x54];
    fs::File::open(main).ok()?.read_exact(&mut h).ok()?;
    if &h[..4] != b"NSO0" {
        return None;
    }
    Some(h[0x40..0x54].iter().map(|b| format!("{:02X}", b)).collect())
}

fn check_candidate(kind: &str, version: &str, dir: &Path, builds: &[(String, String)]) -> Candidate {
    let exefs = dir.join("exefs");
    let romfs = dir.join("romfs");
    let has_main = exefs.join("main").is_file();
    // main alone (or with main.npdm): a patch dump, whose other modules come from a base (pair_patches)
    let patch = has_main && EXEFS_FILES[1..].iter().all(|f| !exefs.join(f).is_file());
    let mut checks: Vec<Check> = if patch {
        vec![Check { label: "exefs/main".into(), ok: true }]
    } else {
        EXEFS_FILES.iter().map(|f| Check { label: format!("exefs/{f}"), ok: exefs.join(f).is_file() }).collect()
    };
    checks.push(Check { label: "romfs/".into(), ok: romfs.is_dir() });
    let mut build = None;
    let mut game_version = String::new();
    if has_main {
        let id = build_id(&exefs.join("main"));
        checks.push(Check { label: "exefs/main is decrypted".into(), ok: id.is_some() });
        if let Some(id) = id {
            if !builds.is_empty() {
                let want = builds.iter().map(|(_, v)| v.as_str()).collect::<Vec<_>>().join(" or ");
                let found = builds.iter().find(|(b, _)| *b == id);
                checks.push(Check { label: format!("supported version ({want})"), ok: found.is_some() });
                game_version = found.map(|(_, v)| v.clone()).unwrap_or_default();
            }
            build = Some(id);
        }
    }
    let ok = checks.iter().all(|c| c.ok);
    Candidate {
        kind: kind.into(),
        version: version.into(),
        path: fwd(dir),
        exefs: fwd(&exefs),
        romfs: fwd(&romfs),
        ok,
        checks,
        build,
        game_version,
        patch,
        base: None,
    }
}

/// The complete candidates (every module, a supported build) of a dump folder laid out as scan() reads it, for a patch dump's base.
fn complete_in(dir: &Path, builds: &[(String, String)]) -> Vec<Candidate> {
    let mut out = Vec::new();
    for (kind, d) in [("folder", dir.to_path_buf()), ("base", dir.join("base"))] {
        if d.join("exefs").is_dir() {
            out.push(check_candidate(kind, "", &d, builds));
        }
    }
    if let Ok(rd) = fs::read_dir(dir.join("updates")) {
        for e in rd.filter_map(|e| e.ok()).filter(|e| e.path().join("exefs").is_dir()) {
            out.push(check_candidate("update", &e.file_name().to_string_lossy(), &e.path(), builds));
        }
    }
    out.retain(|c| c.ok && !c.patch);
    out
}

/// Gives each patch candidate its base: a complete candidate of another supported build, from the same folder first, then from
/// `base_dirs` in order. A patch candidate without one stays not usable, with a check saying so.
fn pair_patches(cands: &mut [Candidate], base_dirs: &[PathBuf], builds: &[(String, String)]) {
    let here: Vec<Candidate> = cands.iter().filter(|c| c.ok && !c.patch).cloned().collect();
    let mut found_elsewhere: Option<Vec<Candidate>> = None;
    for c in cands.iter_mut().filter(|c| c.patch) {
        let mine = c.build.clone();
        let other = |k: &&Candidate| k.build.is_some() && k.build != mine;
        let mut base = here.iter().find(other).cloned();
        if base.is_none() && c.ok {
            let elsewhere = found_elsewhere.get_or_insert_with(|| {
                base_dirs.iter().filter(|d| d.is_dir()).flat_map(|d| complete_in(d, builds)).collect()
            });
            base = elsewhere.iter().find(other).cloned();
        }
        let want = builds.iter().filter(|(b, _)| Some(b) != mine.as_ref()).map(|(_, v)| v.as_str()).collect::<Vec<_>>().join(" or ");
        c.checks.push(Check {
            label: format!("base game files ({}) for the other modules and the rest of the romfs", if want.is_empty() { "another version" } else { &want }),
            ok: base.is_some(),
        });
        c.ok = c.ok && base.is_some();
        c.base = base.map(Box::new);
    }
}

fn is_title_id(s: &str) -> bool {
    s.len() == 16 && s.chars().all(|c| c.is_ascii_hexdigit())
}

fn has_romfs(addon: &Path) -> bool {
    if addon.join("romfs").is_dir() {
        return true;
    }
    // one level down, a numbered folder: dlc/<id>/<n>/romfs
    fs::read_dir(addon).map_or(false, |rd| {
        rd.filter_map(|e| e.ok()).any(|e| {
            let n = e.file_name().to_string_lossy().to_string();
            !n.is_empty() && n.chars().all(|c| c.is_ascii_digit()) && e.path().join("romfs").is_dir()
        })
    })
}

/// The add-ons in `dlc`: folders named by a title id that hold a `romfs/`. Upper-case ids, sorted.
pub fn scan_dlc(dlc: &Path) -> Vec<String> {
    let mut out: Vec<String> = fs::read_dir(dlc)
        .map(|rd| {
            rd.filter_map(|e| e.ok())
                .filter(|e| e.path().is_dir())
                .filter_map(|e| {
                    let name = e.file_name().to_string_lossy().to_string();
                    (is_title_id(&name) && has_romfs(&e.path())).then(|| name.to_uppercase())
                })
                .collect()
        })
        .unwrap_or_default();
    out.sort();
    out
}

fn version_order(a: &str, b: &str) -> std::cmp::Ordering {
    match (a.parse::<u64>(), b.parse::<u64>()) {
        (Ok(x), Ok(y)) => y.cmp(&x),
        (Ok(_), Err(_)) => std::cmp::Ordering::Less,
        (Err(_), Ok(_)) => std::cmp::Ordering::Greater,
        (Err(_), Err(_)) => b.cmp(a),
    }
}

/// The dump at `path`: its candidates, the one used and its add-ons. `builds`: the supported builds, oldest first. `base_dirs`: where
/// else to look for a patch dump's base (pair_patches). `want`: the build ID the player picked, empty for the newest.
pub fn scan(path: &str, builds: &[(String, String)], base_dirs: &[PathBuf], want: &str) -> DumpReport {
    let root = PathBuf::from(path.trim());
    let mut report = DumpReport {
        path: fwd(&root),
        exists: root.is_dir(),
        errors: vec![],
        candidates: vec![],
        chosen: None,
        dlc_dir: None,
        dlc: vec![],
        versions: vec![],
    };
    if path.trim().is_empty() {
        report.errors.push("No folder chosen yet.".into());
        return report;
    }
    if !report.exists {
        report.errors.push("That folder does not exist or cannot be read.".into());
        return report;
    }
    if root.join("exefs").is_dir() {
        report.candidates.push(check_candidate("folder", "", &root, builds));
    }
    let updates = root.join("updates");
    if updates.is_dir() {
        let mut versions: Vec<String> = fs::read_dir(&updates)
            .map(|rd| rd.filter_map(|e| e.ok()).filter(|e| e.path().is_dir()).map(|e| e.file_name().to_string_lossy().to_string()).collect())
            .unwrap_or_default();
        versions.sort_by(|a, b| version_order(a, b));
        for v in versions {
            report.candidates.push(check_candidate("update", &v, &updates.join(&v), builds));
        }
    }
    if root.join("patch").join("exefs").is_dir() {
        report.candidates.push(check_candidate("patch", "", &root.join("patch"), builds));
    }
    if root.join("base").is_dir() {
        report.candidates.push(check_candidate("base", "", &root.join("base"), builds));
    }
    if report.candidates.is_empty() {
        report.errors.push("This folder has no exefs/ folder, and no base/, updates/ or patch/ folder holding one. Pick the folder of your dump that contains exefs/ and romfs/.".into());
        return report;
    }
    let mut dirs: Vec<PathBuf> = base_dirs.to_vec();
    if let Some(parent) = root.parent() {
        dirs.push(parent.to_path_buf());   // a dump of each version side by side: <dumps>/1.2.0 and <dumps>/131072
        if let Ok(rd) = fs::read_dir(parent) {
            let mut sib: Vec<PathBuf> = rd.filter_map(|e| e.ok()).map(|e| e.path()).filter(|p| p.is_dir() && *p != root).collect();
            sib.sort();
            dirs.extend(sib);
        }
    }
    pair_patches(&mut report.candidates, &dirs, builds);
    // newest first: the supported builds are listed oldest first
    let rank = |c: &Candidate| builds.iter().position(|(b, _)| Some(b) == c.build.as_ref()).unwrap_or(0);
    let mut usable: Vec<&Candidate> = report.candidates.iter().filter(|c| c.ok).collect();
    usable.sort_by_key(|c| std::cmp::Reverse(rank(c)));   // stable: the folder order (folder, updates, patch, base) within a build
    for c in &usable {
        let b = c.build.clone().unwrap_or_default();
        if !report.versions.iter().any(|(x, _)| *x == b) {
            report.versions.push((b, c.game_version.clone()));
        }
    }
    report.chosen = usable.iter().find(|c| c.build.as_deref().map_or(false, |b| b.eq_ignore_ascii_case(want))).or(usable.first()).map(|c| (*c).clone());
    // the add-ons: the folder's dlc/, else (a patch dump) the one beside its base: <base>/dlc or <base>/../dlc
    let mut dlc_dirs = vec![root.join("dlc")];
    if let Some(b) = report.chosen.as_ref().and_then(|c| c.base.as_ref()) {
        let bp = PathBuf::from(&b.path);
        dlc_dirs.push(bp.join("dlc"));
        dlc_dirs.extend(bp.parent().map(|p| p.join("dlc")));
    }
    for dlc in dlc_dirs {
        report.dlc = scan_dlc(&dlc);
        if !report.dlc.is_empty() {
            report.dlc_dir = Some(fwd(&dlc));
            break;
        }
    }
    if report.chosen.is_none() {
        let wrong = report.candidates.iter().any(|c| c.checks.iter().any(|k| k.label.starts_with("supported version") && !k.ok));
        let unpaired = report.candidates.iter().any(|c| c.patch && c.base.is_none());
        report.errors.push(if wrong {
            "These game files are a different version from the ones this recomp supports. Dump a supported update.".into()
        } else if unpaired {
            "These game files hold only what the update changed (exefs/main without sdk, subsdk0-2 and rtld). Pick the dump of the base game files as well: Setup looks beside this folder and in the base game files you choose. (If this is a full dump, its copy stopped after main: copy it again.)".into()
        } else {
            "No usable game files found. The folder needs exefs/ (main, sdk, subsdk0, subsdk1, subsdk2, rtld, decrypted) and romfs/.".into()
        });
    }
    report
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn game_paths_for_wine() {
        assert_eq!(game_path(Path::new("save")), "save");
        if cfg!(windows) {
            assert_eq!(game_path(Path::new(r"C:\games\fefw\exefs")), "C:/games/fefw/exefs");
        } else {
            assert_eq!(game_path(Path::new("/home/deck/fefw/exefs")), "Z:/home/deck/fefw/exefs");
        }
    }

    #[test]
    fn build_id_of_an_nso_header() {
        let dir = std::env::temp_dir().join(format!("fefw_dump_test_{}", std::process::id()));
        fs::create_dir_all(&dir).unwrap();
        let mut h = vec![0u8; 0x60];
        h[..4].copy_from_slice(b"NSO0");
        h[0x40] = 0xdb;
        h[0x53] = 0x0e;
        fs::write(dir.join("main"), &h).unwrap();
        assert_eq!(build_id(&dir.join("main")).unwrap(), format!("DB{}0E", "00".repeat(18)));
        h[0] = b'X';
        fs::write(dir.join("main"), &h).unwrap();
        assert_eq!(build_id(&dir.join("main")), None);
        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn dlc_folders_need_a_title_id_and_a_romfs() {
        let dir = std::env::temp_dir().join(format!("fefw_dlc_test_{}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        fs::create_dir_all(dir.join("04007ef01f8af002").join("romfs")).unwrap();
        fs::create_dir_all(dir.join("04007EF01F8AF001").join("0").join("romfs")).unwrap();
        fs::create_dir_all(dir.join("04007EF01F8AF003")).unwrap();
        fs::create_dir_all(dir.join("notes").join("romfs")).unwrap();
        assert_eq!(scan_dlc(&dir), vec!["04007EF01F8AF001".to_string(), "04007EF01F8AF002".to_string()]);
        assert!(scan_dlc(&dir.join("missing")).is_empty());
        let _ = fs::remove_dir_all(&dir);
    }

    const OLD: &str = "DB93B0125F4850601D61C3EDDE012F8EB2ECFE77";
    const NEW: &str = "BDE67CF40E0FE77113188F3AA9D01DD545C6B536";

    fn builds() -> Vec<(String, String)> {
        vec![(OLD.into(), "131072".into()), (NEW.into(), "1.2.0".into())]
    }

    /// A dump folder: exefs/ with main of build `bid` (and the other modules when `complete`), romfs/.
    fn put_dump(dir: &Path, bid: &str, complete: bool) {
        fs::create_dir_all(dir.join("exefs")).unwrap();
        fs::create_dir_all(dir.join("romfs")).unwrap();
        let mut h = vec![0u8; 0x60];
        h[..4].copy_from_slice(b"NSO0");
        for i in 0..20 {
            h[0x40 + i] = u8::from_str_radix(&bid[2 * i..2 * i + 2], 16).unwrap();
        }
        fs::write(dir.join("exefs").join("main"), &h).unwrap();
        fs::write(dir.join("exefs").join("main.npdm"), b"npdm").unwrap();
        if complete {
            for f in &EXEFS_FILES[1..] {
                fs::write(dir.join("exefs").join(f), b"x").unwrap();
            }
        }
    }

    /// A test's own folder, one level down in its own parent: scan() also looks beside the picked folder, which must not find the
    /// dumps of the other tests in the temp folder.
    fn tmp(name: &str) -> PathBuf {
        let top = std::env::temp_dir().join(format!("fefw_scan_{name}_{}", std::process::id()));
        let _ = fs::remove_dir_all(&top);
        let d = top.join("t");
        fs::create_dir_all(&d).unwrap();
        d
    }

    #[test]
    fn settings_distinguish_missing_files_from_an_unsupported_build() {
        let d = tmp("scene_version");
        assert_eq!(scan(&fwd(&d), &builds(), &[], "").scene_version(), None);
        put_dump(&d, "1111111111111111111111111111111111111111", true);
        let report = scan(&fwd(&d), &builds(), &[], "");
        assert!(report.chosen.is_none());
        assert_eq!(report.scene_version().as_deref(), Some(""));
        put_dump(&d, NEW, true);
        assert_eq!(scan(&fwd(&d), &builds(), &[], "").scene_version().as_deref(), Some("1.2.0"));
        let _ = fs::remove_dir_all(d.parent().unwrap());
    }

    #[test]
    fn patch_dump_alone_is_not_usable() {
        let d = tmp("alone");
        put_dump(&d.join("patch"), NEW, false);
        let r = scan(&fwd(&d), &builds(), &[], "");
        assert!(r.chosen.is_none());
        assert!(r.candidates[0].patch);
        assert!(r.errors[0].contains("only what the update changed"), "{:?}", r.errors);
        let _ = fs::remove_dir_all(d.parent().unwrap());
    }

    #[test]
    fn patch_dump_with_base_in_the_same_folder() {
        let d = tmp("same");
        put_dump(&d.join("patch"), NEW, false);
        put_dump(&d.join("base"), OLD, true);
        let r = scan(&fwd(&d), &builds(), &[], "");
        // both versions are usable: the newest is used unless the player picks
        assert_eq!(r.versions.iter().map(|(_, v)| v.as_str()).collect::<Vec<_>>(), vec!["1.2.0", "131072"]);
        let c = r.chosen.clone().unwrap();
        assert_eq!(c.build.as_deref(), Some(NEW));
        assert!(c.patch);
        assert_eq!(c.base.as_ref().unwrap().build.as_deref(), Some(OLD));
        assert_eq!(c.base.as_ref().unwrap().path, fwd(&d.join("base")));
        let r = scan(&fwd(&d), &builds(), &[], &OLD.to_lowercase());
        assert_eq!(r.chosen.unwrap().build.as_deref(), Some(OLD));
        let _ = fs::remove_dir_all(d.parent().unwrap());
    }

    #[test]
    fn patch_dump_base_from_elsewhere() {
        let d = tmp("elsewhere");
        let patch = d.join("FEFW 1.2.0").join("patch");
        put_dump(&patch, NEW, false);
        let base_root = d.join("other").join("nup_dump");
        put_dump(&base_root.join("base"), OLD, true);
        fs::create_dir_all(base_root.join("dlc").join("04007EF01F8AF001").join("romfs")).unwrap();
        // the patch folder picked directly: the base comes from the folders the launcher names
        let r = scan(&fwd(&patch), &builds(), &[base_root.clone()], "");
        let c = r.chosen.clone().unwrap();
        assert_eq!(c.kind, "folder");
        assert_eq!(c.base.unwrap().path, fwd(&base_root.join("base")));
        assert_eq!(r.versions.len(), 1);            // one version: nothing to pick
        assert_eq!(r.dlc, vec!["04007EF01F8AF001".to_string()]);   // the add-ons beside the base
        // a base of the same build does not count
        let r = scan(&fwd(&patch), &builds(), &[patch.parent().unwrap().to_path_buf()], "");
        assert!(r.chosen.is_none());
        let _ = fs::remove_dir_all(d.parent().unwrap());
    }

    #[test]
    fn patch_dump_base_beside_it() {
        let d = tmp("beside");
        put_dump(&d.join("1.2.0"), NEW, false);
        put_dump(&d.join("131072"), OLD, true);
        let r = scan(&fwd(&d.join("1.2.0")), &builds(), &[], "");
        assert_eq!(r.chosen.unwrap().base.unwrap().path, fwd(&d.join("131072")));
        let _ = fs::remove_dir_all(&d);
    }

    #[test]
    fn complete_dump_of_either_version() {
        let d = tmp("complete");
        put_dump(&d, OLD, true);
        let r = scan(&fwd(&d), &builds(), &[], NEW);   // the picked version is not here: the one that is
        let c = r.chosen.unwrap();
        assert_eq!((c.build.as_deref(), c.patch, c.base.is_none()), (Some(OLD), false, true));
        let _ = fs::remove_dir_all(&d);
    }

    #[test]
    fn package_hash_list_both_shapes() {
        let one: serde_json::Value = serde_json::json!({"version": "update 131072", "main_build_id": OLD.to_lowercase()});
        assert_eq!(hash_builds(&one), vec![(OLD.to_string(), "131072".to_string())]);
        let two = serde_json::json!({"builds": [one, {"version": "update 1.2.0", "main_build_id": NEW.to_lowercase(), "base": OLD}]});
        assert_eq!(hash_builds(&two), builds());
    }
}
