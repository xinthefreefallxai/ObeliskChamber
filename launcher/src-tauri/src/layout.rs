//! Each supported update of the game keeps its own saves, save backups and mods: the newest update (1.2.0) uses the plain folders
//! (`save`, `save-backups`, `mods`), an older one the folder with its version after it (`save-131072`, `save-backups-131072`,
//! `mods-131072`).
//!
//! The layout before (releases up to 0.4.x, and the PR 414 test builds) was the other way round: the plain folder held 131072's
//! files and 1.2.0 had `-1.2.0` folders. `flip` changes it once per folder and then writes the marker file `<folder>.layout` beside
//! the folder (not in it, so that restoring, importing or deleting the folder keeps it and backups don't count it). Without the
//! marker: the plain folder, if any, becomes the `-131072` folder unless that one exists already (then the plain folder is taken to
//! be the newest update's from a flip that stopped before its marker), and the `-1.2.0` folder, if any, becomes the plain one when
//! that is free. Nothing is deleted; a step that fails leaves the marker unwritten, so that the next start tries again. The game
//! does the same for its save folder at start (game-build/fefw/src/fefw_main.cpp flip_layout), for players who start
//! ObeliskChamber.exe without this launcher; Set up reads the version's mods folder (game-build/release/fefw_build.py mods_dir).

use std::fs;
use std::path::{Path, PathBuf};

/// Beside each flipped folder: `<folder>.layout` (fefw_main.cpp kLayoutMarker).
pub const MARKER_SUFFIX: &str = ".layout";
const NEWEST: &str = "1.2.0";
const OLD_SUFFIX: &str = "-131072";
/// PR 414's name for 1.2.0's folders.
const TEST_SUFFIX: &str = "-1.2.0";
/// main's build ID of update 131072, the only update older than the newest (fefw_main.cpp kMainBuilds).
const BUILD_131072: &str = "DB93B0125F4850601D61C3EDDE012F8EB2ECFE77";

/// The folder suffix of main's build `build` (upper- or lower-case hex): "-131072" for 131072, "" for the newest update and for an
/// unknown or empty build.
pub fn suffix_of(build: &str) -> &'static str {
    if build.len() >= 40 && build[..40].eq_ignore_ascii_case(BUILD_131072) {
        OLD_SUFFIX
    } else {
        ""
    }
}

/// `base` with `suffix` after its last component (save -> save-131072).
pub fn with_suffix(base: &Path, suffix: &str) -> PathBuf {
    if suffix.is_empty() {
        return base.to_path_buf();
    }
    match base.file_name() {
        Some(n) => base.with_file_name(format!("{}{suffix}", n.to_string_lossy())),
        None => base.to_path_buf(),
    }
}

fn sibling(base: &Path, suffix: &str) -> Option<PathBuf> {
    base.file_name().map(|n| base.with_file_name(format!("{}{suffix}", n.to_string_lossy())))
}

/// The marker of `base` (None for a path without a last component, such as a drive root).
pub fn marker(base: &Path) -> Option<PathBuf> {
    sibling(base, MARKER_SUFFIX)
}

/// Whether `base` was flipped already (or needs no flip: no last component).
pub fn is_flipped(base: &Path) -> bool {
    marker(base).map_or(true, |m| m.exists())
}

/// Changes the folder `base` of the layout before (see the module comment) once. Ok(Some(note)) when it moved something, Ok(None)
/// when there was nothing to move; Err when a move failed (nothing marked, the next call tries again).
pub fn flip(base: &Path) -> Result<Option<String>, String> {
    let (Some(m), Some(old), Some(test)) = (marker(base), sibling(base, OLD_SUFFIX), sibling(base, TEST_SUFFIX)) else {
        return Ok(None);
    };
    if m.exists() {
        return Ok(None);
    }
    let mut notes = Vec::new();
    if base.exists() && !old.exists() {
        fs::rename(base, &old).map_err(|e| format!("Moving {} to {} failed: {e}", base.display(), old.display()))?;
        notes.push(format!("{} -> {} (update 131072)", base.display(), old.display()));
    }
    if test.is_dir() {
        if base.exists() {
            notes.push(format!("{} was left as it is: {} is update 1.2.0's folder already", test.display(), base.display()));
        } else {
            fs::rename(&test, base).map_err(|e| format!("Moving {} to {} failed: {e}", test.display(), base.display()))?;
            notes.push(format!("{} -> {} (update 1.2.0)", test.display(), base.display()));
        }
    }
    if let Some(parent) = m.parent() {
        let _ = fs::create_dir_all(parent);
    }
    if let Err(e) = fs::write(&m, format!("{} = update {NEWEST}, {}{OLD_SUFFIX} = update 131072\n",
                          base.file_name().map(|n| n.to_string_lossy().into_owned()).unwrap_or_default(),
                          base.file_name().map(|n| n.to_string_lossy().into_owned()).unwrap_or_default()))
    {
        notes.push(format!("could not write {} ({e}): the folders are checked again at the next start", m.display()));
    }
    Ok(if notes.is_empty() { None } else { Some(notes.join("; ")) })
}

/// Flips each folder, collecting what moved and what could not be moved (one line each).
pub fn flip_all(bases: &[PathBuf]) -> Vec<String> {
    let mut out = Vec::new();
    for b in bases {
        match flip(b) {
            Ok(Some(n)) => out.push(format!("Moved {n}.")),
            Ok(None) => {}
            Err(e) => out.push(format!("{e} (tried again at the next start)")),
        }
    }
    out
}

#[cfg(test)]
mod tests {
    use super::*;

    fn tmp(name: &str) -> PathBuf {
        let d = std::env::temp_dir().join(format!("obc_layout_{}_{name}", std::process::id()));
        let _ = fs::remove_dir_all(&d);
        fs::create_dir_all(&d).unwrap();
        d
    }
    fn put(p: &Path, text: &str) {
        fs::create_dir_all(p.parent().unwrap()).unwrap();
        fs::write(p, text).unwrap();
    }
    fn read(p: PathBuf) -> String {
        fs::read_to_string(p).unwrap()
    }

    #[test]
    fn suffix_by_build() {
        assert_eq!(suffix_of(BUILD_131072), "-131072");
        assert_eq!(suffix_of(&BUILD_131072.to_lowercase()), "-131072");
        assert_eq!(suffix_of("BDE67CF40E0FE77113188F3AA9D01DD545C6B536"), "");
        assert_eq!(suffix_of(""), "");
        assert_eq!(with_suffix(Path::new("a/save"), "-131072"), PathBuf::from("a/save-131072"));
        assert_eq!(with_suffix(Path::new("a/save"), ""), PathBuf::from("a/save"));
        assert_eq!(marker(Path::new("a/save")), Some(PathBuf::from("a/save.layout")));
    }

    #[test]
    fn old_layout_with_both_versions() {
        let d = tmp("both");
        put(&d.join("save/account/a.meta"), "131072");
        put(&d.join("save-1.2.0/account/a.meta"), "1.2.0");
        assert!(flip(&d.join("save")).unwrap().is_some());
        assert_eq!(read(d.join("save-131072/account/a.meta")), "131072");
        assert_eq!(read(d.join("save/account/a.meta")), "1.2.0");
        assert!(is_flipped(&d.join("save")));
        assert!(!d.join("save/save.layout").exists() && !d.join("save-1.2.0").exists());
        assert_eq!(flip(&d.join("save")).unwrap(), None); // once only
        let _ = fs::remove_dir_all(&d);
    }

    #[test]
    fn old_layout_131072_only() {
        let d = tmp("old");
        put(&d.join("mods/a/romfs/x"), "m");
        assert!(flip(&d.join("mods")).unwrap().is_some());
        assert!(d.join("mods-131072/a/romfs/x").is_file());
        assert!(!d.join("mods").exists());
        // a folder made after the flip (Play makes mods, the first backup save-backups) stays the newest update's
        put(&d.join("mods/b/romfs/y"), "n");
        assert_eq!(flip(&d.join("mods")).unwrap(), None);
        assert!(d.join("mods/b/romfs/y").is_file());
        let _ = fs::remove_dir_all(&d);
    }

    #[test]
    fn fresh_install_is_marked_without_moving() {
        let d = tmp("fresh");
        assert_eq!(flip(&d.join("save-backups")).unwrap(), None);
        assert!(is_flipped(&d.join("save-backups")));
        assert!(!d.join("save-backups").exists() && !d.join("save-backups-131072").exists());
        // the save folder in a parent that does not exist yet
        assert_eq!(flip(&d.join("x/save")).unwrap(), None);
        assert!(is_flipped(&d.join("x/save")));
        let _ = fs::remove_dir_all(&d);
    }

    #[test]
    fn test_folder_alone_becomes_the_plain_one() {
        // a PR 414 tester who only ran 1.2.0, or a flip whose second move failed earlier
        let d = tmp("testonly");
        put(&d.join("save-backups-1.2.0/b/a.meta"), "1.2.0");
        assert!(flip(&d.join("save-backups")).unwrap().is_some());
        assert_eq!(read(d.join("save-backups/b/a.meta")), "1.2.0");
        assert!(!d.join("save-backups-131072").exists());
        let e = tmp("second");
        put(&e.join("save-131072/a.meta"), "131072");
        put(&e.join("save-1.2.0/a.meta"), "1.2.0");
        assert!(flip(&e.join("save")).unwrap().is_some());
        assert_eq!(read(e.join("save/a.meta")), "1.2.0");
        assert_eq!(read(e.join("save-131072/a.meta")), "131072");
        let _ = fs::remove_dir_all(&d);
        let _ = fs::remove_dir_all(&e);
    }

    #[test]
    fn nothing_is_deleted_or_overwritten() {
        // an empty plain folder moves like a full one (no delete); a plain folder next to an existing -131072 one stays the plain one
        let d = tmp("empty");
        fs::create_dir_all(d.join("save")).unwrap();
        put(&d.join("save-1.2.0/a.meta"), "1.2.0");
        assert!(flip(&d.join("save")).unwrap().is_some());
        assert!(d.join("save-131072").is_dir());
        assert_eq!(read(d.join("save/a.meta")), "1.2.0");
        let e = tmp("stopped");
        put(&e.join("save/a.meta"), "x");
        put(&e.join("save-131072/a.meta"), "y");
        put(&e.join("save-1.2.0/a.meta"), "z");
        assert!(flip(&e.join("save")).unwrap().is_some()); // the note says save-1.2.0 was left
        assert_eq!(read(e.join("save/a.meta")), "x");
        assert_eq!(read(e.join("save-131072/a.meta")), "y");
        assert_eq!(read(e.join("save-1.2.0/a.meta")), "z");
        assert!(is_flipped(&e.join("save")));
        let _ = fs::remove_dir_all(&d);
        let _ = fs::remove_dir_all(&e);
    }
}
