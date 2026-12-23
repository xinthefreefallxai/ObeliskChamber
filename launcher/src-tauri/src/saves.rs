//! Save backups: copies of the game's save folder in `save-backups/` of the run folder, made by the launcher before Play when
//! something changed (the first Play, a new launcher version, Set up built the game again) and at most once a day otherwise, plus
//! the player's own "Back up now". The newest AUTO_KEEP automatic ones are kept; the player's own and the safety copies made before
//! a restore or an import are never removed by the launcher.
//! Restore puts a backup back; Import puts in the saves of another install (fefw-recomp, EmblemWeave, an older ObeliskChamber): both
//! first make a safety copy of the current saves, and replace the save folder as a whole (never a merge, which could mix the files of
//! two playthroughs). Nothing here runs while the game runs (main.rs), and nothing is ever written into the source of an import.
//!
//! The save folder is the game's `[fs] save_dir` (runtime/src/services/common.cpp save_dir): a path relative to the run folder (the
//! launcher writes `save`), an absolute one (`Z:/x` is /x on Linux), or, when empty, `%APPDATA%\FortunesWeaveRecompPC\save` on Windows.
//! Inside it, account saves are `account/<user id>/` with `account/<user id>.meta` beside it (runtime/src/services/fs.cpp).
//! The newest update (1.2.0) uses that folder; update 131072 keeps its saves in it with its version after it (`save-131072`, and
//! `save-backups-131072` for its backups; layout.rs, game-build/fefw/src/fefw_main.cpp version_saves): the pages here follow the version
//! the game is set up for, read from main in the ini's `[fs] exefs` as the game does. flip_folders changes the layout before once.

use std::fs;
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, Ordering};
use std::time::{SystemTime, UNIX_EPOCH};

use serde::{Deserialize, Serialize};

pub const DIR: &str = "save-backups";
/// Automatic backups kept (the newest ones).
pub const AUTO_KEEP: usize = 5;
/// A save folder larger than this is not copied (a wrong [fs] save_dir pointing at a whole drive, for one).
const MAX_BYTES: u64 = 2 * 1024 * 1024 * 1024;
const MAX_FILES: u64 = 100_000;
/// An automatic backup at most this often when nothing else changed.
const DAILY: u64 = 24 * 3600;
const META: &str = "backup.json";
/// The account save folder of the game's own user (runtime ObeliskChamber_core.cpp: uid 0x1 / "FEFWRcmp", as fs.cpp names it),
/// the same in fefw-recomp and EmblemWeave, whose runtime this one comes from.
pub const DEFAULT_USER: &str = "0100000000000000706d635257464546";

/// Reasons a backup is made. The first four are automatic (pruned to AUTO_KEEP).
const AUTO_REASONS: [&str; 4] = ["first", "update", "setup", "daily"];

#[derive(Serialize, Deserialize, Clone, Default, Debug, PartialEq)]
#[serde(default)]
pub struct Backup {
    /// The folder's name in save-backups/.
    pub name: String,
    /// Seconds since 1970.
    pub made_at: u64,
    /// first, update, setup, daily (automatic); manual; before-restore, before-import
    pub reason: String,
    /// The launcher version that made it.
    pub version: String,
    pub files: u64,
    pub bytes: u64,
}

#[derive(Serialize, Default)]
pub struct Info {
    /// The save folder, None when it cannot be known (an empty [fs] save_dir on Linux: it is inside the Wine prefix).
    pub root: Option<String>,
    pub root_exists: bool,
    pub backups_dir: String,
    /// Newest first.
    pub backups: Vec<Backup>,
    /// Windows: saves in the game's default folder (%APPDATA%\FortunesWeaveRecompPC\save) while the save folder is another one, as
    /// left by a build that kept them there: Import brings them over.
    pub elsewhere: Option<String>,
    /// Why the last automatic backup before Play failed, until a backup works again (the Play page shows it: the launcher has no
    /// console to print it to).
    pub auto_error: Option<String>,
}

static AUTO_ERROR: std::sync::Mutex<Option<String>> = std::sync::Mutex::new(None);

/// A restore or an import is replacing the save folder: Play waits (main.rs play), and a second one is refused.
static REPLACING: AtomicBool = AtomicBool::new(false);
pub fn replacing() -> bool {
    REPLACING.load(Ordering::SeqCst)
}
struct Replacing;
impl Replacing {
    fn take() -> Result<Replacing, String> {
        REPLACING.compare_exchange(false, true, Ordering::SeqCst, Ordering::SeqCst).map(|_| Replacing).map_err(|_| "The saves are already being replaced: wait for that first.".to_string())
    }
}
impl Drop for Replacing {
    fn drop(&mut self) {
        REPLACING.store(false, Ordering::SeqCst);
    }
}

/// Whether any ObeliskChamber.exe runs on this PC (started by another launcher window, Steam or by hand: this launcher's own status
/// does not see those). When it cannot be told, false.
pub fn game_running_anywhere() -> bool {
    #[cfg(windows)]
    {
        use std::os::windows::process::CommandExt;
        let out = std::process::Command::new("tasklist.exe")
            .args(["/NH", "/FO", "CSV", "/FI", "IMAGENAME eq ObeliskChamber.exe"])
            .creation_flags(0x0800_0000) // CREATE_NO_WINDOW
            .output();
        return out.map(|o| String::from_utf8_lossy(&o.stdout).to_ascii_lowercase().contains("\"obeliskchamber.exe\"")).unwrap_or(false);
    }
    #[cfg(not(windows))]
    {
        // [O]: matches the game but not this text, so two checks at once do not find each other's pgrep
        std::process::Command::new("pgrep").args(["-f", "[O]beliskChamber.exe"]).output().map(|o| o.status.success()).unwrap_or(false)
    }
}

/// Neither folder may hold the other: a restore would move the backups away with the saves.
fn apart(root: &Path, game_dir: &Path) -> Result<(), String> {
    let b = backups_dir(game_dir);
    let canon = |p: &Path| fs::canonicalize(p).unwrap_or_else(|_| p.to_path_buf());
    let (r, b) = (canon(root), canon(&b));
    if r.starts_with(&b) || b.starts_with(&r) {
        return Err(format!("The save folder ({}) and the backups ({}) overlap: set Save folder in Settings to a folder of its own.", root.display(), b.display()));
    }
    Ok(())
}

fn now() -> u64 {
    SystemTime::now().duration_since(UNIX_EPOCH).map(|d| d.as_secs()).unwrap_or(0)
}

/// The suffix of the save folder of the update the run folder is set up for: main's build ID in the ini's `[fs] exefs` (ini_path:
/// relative to the run folder, or absolute; `Z:/...` on Linux). "-131072" for 131072; "" for the newest update and when it cannot be read (layout::suffix_of).
pub fn version_suffix(game_dir: &Path) -> &'static str {
    let ex = crate::mods::game_setting(game_dir, "fs", "exefs").unwrap_or_default();
    let ex = if ex.trim().is_empty() { "exefs" } else { ex.as_str() };
    let Some(ex) = ini_path(game_dir, ex) else { return "" };
    let main = ex.join("main");
    let mut h = [0u8; 0x54];
    let ok = fs::File::open(&main).and_then(|mut f| std::io::Read::read_exact(&mut f, &mut h)).is_ok() && &h[..4] == b"NSO0";
    let id: String = if ok { h[0x40..0x54].iter().map(|b| format!("{b:02X}")).collect() } else { String::new() };
    crate::layout::suffix_of(&id)
}

/// The game's save folder for this run folder: [fs] save_dir, with the set-up update's suffix (version_suffix).
pub fn save_root(game_dir: &Path) -> Option<PathBuf> {
    Some(crate::layout::with_suffix(&save_base(game_dir)?, version_suffix(game_dir)))
}

/// [fs] save_dir itself: the newest update's save folder.
fn save_base(game_dir: &Path) -> Option<PathBuf> {
    let v = crate::mods::game_setting(game_dir, "fs", "save_dir").unwrap_or_default();
    if v.trim().is_empty() {
        if cfg!(windows) {
            let appdata = std::env::var_os("APPDATA")?;
            return Some(PathBuf::from(appdata).join("FortunesWeaveRecompPC").join("save"));
        }
        return None;
    }
    ini_path(game_dir, &v)
}

/// A folder path from ObeliskChamber.ini as a path here: relative to the run folder unless absolute. On Linux the game runs under
/// Wine, so the launcher writes absolute paths as `Z:/...` (dump::game_path): `Z:/x` is /x, and another drive of the Wine prefix
/// (C:/users/...) is no path here (None).
fn ini_path(game_dir: &Path, v: &str) -> Option<PathBuf> {
    let v = v.trim().replace('\\', "/");
    if !cfg!(windows) {
        if let Some(rest) = v.strip_prefix("Z:").or_else(|| v.strip_prefix("z:")) {
            return Some(PathBuf::from(rest));
        }
        if v.len() >= 2 && v.as_bytes()[1] == b':' && v.as_bytes()[0].is_ascii_alphabetic() {
            return None;
        }
    }
    let p = PathBuf::from(v);
    Some(if p.is_absolute() { p } else { game_dir.join(p) })
}

/// The backups of the set-up update's saves: save-backups for 1.2.0, save-backups-131072 for 131072, so a restore never puts one
/// version's saves into the other's folder.
pub fn backups_dir(game_dir: &Path) -> PathBuf {
    crate::layout::with_suffix(&game_dir.join(DIR), version_suffix(game_dir))
}

/// The folders of the layout before (save, save-backups and mods held 131072's files; layout.rs) changed once: what moved, and what
/// could not be moved, one line each. Called before anything here or on the Mods page reads them, and before Set up and Play.
pub fn flip_folders(game_dir: &Path) -> Vec<String> {
    let bases = layout_bases(game_dir);
    if bases.iter().all(|b| crate::layout::is_flipped(b)) {
        return linux_131072_fix(game_dir); // the usual case: no process list (linux_fix_due says what the fix reads)
    }
    if game_running_anywhere() {
        return vec!["The save and mods folders change to the new layout at the next start without the game running.".into()];
    }
    let mut out = crate::layout::flip_all(&bases);
    out.extend(linux_131072_fix(game_dir));
    out
}

/// Beside the save backups: written once linux_131072_fix has moved what it found, or found that another update was set up here.
const LINUX_FIX_MARKER: &str = "save-backups-131072.linuxfix";

/// What launcher 0.5.0 on Linux put in the newest update's plain folders for a run folder set up for 131072 (misplaced_131072).
#[derive(Clone, Debug, Default, PartialEq)]
pub struct Misplaced {
    /// The plain save folder holds account saves and can move (update 131072's holds none).
    pub saves: bool,
    /// The plain save folder holds account saves but update 131072's holds saves too: they stay (Import can bring them over).
    pub saves_stay: bool,
    pub backups: usize,
    pub mods: usize,
}

/// Launcher 0.5.0 on Linux could not read the ini's `Z:/...` exefs path (fixed in ini_path), so for a run folder set up for 131072
/// its Saves and Mods pages used the newest update's plain folders: mods installed there, saves restored or imported there and the
/// backups it made went to `mods`, `save` and `save-backups`, which 131072's game never reads. Those folders hold a player's real
/// 1.2.0 files only if 1.2.0 was set up in this run folder, which shader_cache/setup.json records (only_131072_set_up; Kai chose the
/// automatic move over asking the player, Dec 20 2026, knowing a record dropped by a later translator change can't be seen), or if
/// the save folder is shared with another install (a save folder outside the run folder is never moved). Linux only, after the layout
/// flip, while set up for 131072, once.
fn misplaced_131072(game_dir: &Path) -> Option<Misplaced> {
    // a linked plain folder points outside the run folder (another install, a sync folder): never moved out of
    let count = |p: &Path| if is_link(p) { 0 } else { fs::read_dir(p).map(|rd| rd.flatten().count()).unwrap_or(0) };
    let mut m = Misplaced { mods: count(&game_dir.join("mods")), backups: count(&game_dir.join(DIR)), ..Default::default() };
    if let Some((plain, to)) = movable_save(game_dir) {
        if holds_anything(&plain.join("account")) {
            if is_link(&to) || holds_anything(&to) {
                m.saves_stay = true;
            } else {
                m.saves = true;
            }
        }
    }
    (m != Misplaced::default()).then_some(m)
}

/// Whether the check is due: Linux, not done yet (the marker), set up for 131072, after the layout flip. On Windows nothing is
/// read; on Linux one stat once done, else also the ini and main's header (version_suffix).
fn linux_fix_due(game_dir: &Path) -> bool {
    !cfg!(windows) && !game_dir.join(LINUX_FIX_MARKER).exists() && version_suffix(game_dir) == "-131072"
        && layout_bases(game_dir).iter().all(|b| crate::layout::is_flipped(b))
}

fn is_link(p: &Path) -> bool {
    fs::symlink_metadata(p).is_ok_and(|m| m.file_type().is_symlink())
}

/// The plain save folder and update 131072's, when the save folder is the run folder's own (not one shared with another install,
/// not a link to one).
fn movable_save(game_dir: &Path) -> Option<(PathBuf, PathBuf)> {
    let plain = save_base(game_dir)?;
    if is_link(&plain) {
        return None;
    }
    let canon = |p: &Path| fs::canonicalize(p).unwrap_or_else(|_| p.to_path_buf());
    let parent = plain.parent().map(canon)?;
    if !parent.starts_with(canon(game_dir)) {
        return None;
    }
    let to = crate::layout::with_suffix(&plain, "-131072");
    Some((plain, to))
}

/// Whether `dir` holds any file or link, at any depth (links are not followed and count: a mod manager's linked files are content).
fn holds_anything(dir: &Path) -> bool {
    let mut stack = vec![dir.to_path_buf()];
    while let Some(d) = stack.pop() {
        let Ok(rd) = fs::read_dir(&d) else { continue };
        for e in rd.flatten() {
            match e.file_type() {
                Ok(t) if t.is_dir() => stack.push(e.path()),
                _ => return true,
            }
        }
    }
    false
}

/// Moves what misplaced_131072 found into update 131072's folders, once (called by flip_folders, so before Set up, Play and the
/// Saves and Mods pages): the save folder as a whole (only when 131072's holds no file), then each backup and each mod whose name is
/// free there (an entry there holding no file or link gives way). Nothing is overwritten or deleted; what stays is named. The marker
/// is written in every case, so it never runs again (Kai): nothing found, another update set up here or no record of which were
/// (nothing moves), moved, or a move failed (that item stays where it was). One
/// line per folder (Set up shows them; the pages print them; the marker keeps them).
fn linux_131072_fix(game_dir: &Path) -> Vec<String> {
    if !linux_fix_due(game_dir) {
        return Vec::new();
    }
    // the pages and Play call this from several threads: one at a time, and the second finds the marker
    static ONE: std::sync::Mutex<()> = std::sync::Mutex::new(());
    let _one = ONE.lock().unwrap_or_else(|e| e.into_inner());
    if game_dir.join(LINUX_FIX_MARKER).exists() {
        return Vec::new();
    }
    let mark = |why: &str| {
        let _ = fs::write(game_dir.join(LINUX_FIX_MARKER), format!("{why}\n"));
    };
    // decided once (Kai): whatever is found or not, it is not looked at again, except after a move that failed
    if misplaced_131072(game_dir).is_none() {
        mark("nothing to move");
        return Vec::new();
    }
    match only_131072_set_up(game_dir) {
        Some(true) => {}
        Some(false) => {
            mark("another update was set up here: nothing moved");
            return Vec::new();
        }
        None => {
            mark("which updates were set up here cannot be told: nothing moved");
            return Vec::new();
        }
    }
    if game_running_anywhere() {
        return vec!["Saves and mods put in update 1.2.0's folders by the previous launcher move to update 131072's at the next start without the game running.".into()];
    }
    let mut lines = Vec::new();
    let mut failed = false;
    if let Some((plain, to)) = movable_save(game_dir) {
        if holds_anything(&plain.join("account")) {
            if is_link(&to) || holds_anything(&to) {
                lines.push(format!("{} stays: {} holds update 131072's saves already (Import saves can bring them over).", plain.display(), to.display()));
            } else {
                let cleared = !to.exists() || fs::remove_dir_all(&to).is_ok();
                match if cleared { fs::rename(&plain, &to).map_err(|e| e.to_string()) } else { Err("cannot clear the empty folder".into()) } {
                    Ok(()) => lines.push(format!("Moved the saves in {} to {}.", plain.display(), to.display())),
                    Err(e) => {
                        failed = true;
                        lines.push(format!("Moving {} to {} failed: {e}", plain.display(), to.display()));
                    }
                }
            }
        }
    }
    for base in [game_dir.join(DIR), game_dir.join("mods")].into_iter().filter(|b| !is_link(b)) {
        failed |= move_entries(&base, &crate::layout::with_suffix(&base, "-131072"), &mut lines);
    }
    // once, even when a move failed (a locked file, a mods-131072 linked to another drive): each item moved whole or stayed where it
    // was, and the marker says which
    let head = if failed { "moved, some moves failed" } else { "moved" };
    if let Err(e) = fs::write(game_dir.join(LINUX_FIX_MARKER), format!("{head}\n{}\n", lines.join("\n"))) {
        lines.push(format!("Could not write {} ({e}).", game_dir.join(LINUX_FIX_MARKER).display()));
    }
    lines
}

/// Whether only update 131072 was ever set up in this run folder, by shader_cache/setup.json (its active build and the builds under
/// "versions"); None when that cannot be told (no setup.json, or one naming no build: releases before the per-version records, PR
/// 414's test builds, or a translation that stopped).
fn only_131072_set_up(game_dir: &Path) -> Option<bool> {
    let v: serde_json::Value = serde_json::from_str(&fs::read_to_string(game_dir.join("shader_cache").join("setup.json")).ok()?).ok()?;
    let mut builds: Vec<String> = v["versions"].as_object().map(|m| m.keys().cloned().collect()).unwrap_or_default();
    if let Some(b) = v["build"].as_str() {
        builds.push(b.to_string());
    }
    if builds.is_empty() {
        return None;
    }
    Some(builds.iter().all(|b| crate::layout::suffix_of(b) == "-131072"))
}

/// Moves each entry of `from` into `to` (made when missing) unless its name is taken there by something holding a file or link; an
/// entry there holding nothing (empty folders) gives way. Notes go to `lines`; true when a move failed.
fn move_entries(from: &Path, to: &Path, lines: &mut Vec<String>) -> bool {
    let Ok(rd) = fs::read_dir(from) else { return false };
    let entries: Vec<_> = rd.flatten().collect();
    if entries.is_empty() {
        return false;
    }
    if let Err(e) = fs::create_dir_all(to) {
        lines.push(format!("Could not make {} ({e}).", to.display()));
        return true;
    }
    let (mut moved, mut stayed, mut failed) = (0, Vec::new(), false);
    for e in entries {
        let dest = to.join(e.file_name());
        if fs::symlink_metadata(&dest).is_ok() {
            let empty_dir = fs::symlink_metadata(&dest).is_ok_and(|m| m.is_dir()) && !holds_anything(&dest);
            if !(empty_dir && fs::remove_dir_all(&dest).is_ok()) {
                stayed.push(e.file_name().to_string_lossy().into_owned());
                continue;
            }
        }
        match fs::rename(e.path(), &dest) {
            Ok(()) => moved += 1,
            Err(err) => {
                lines.push(format!("Moving {} to {} failed: {err}", e.path().display(), dest.display()));
                failed = true;
            }
        }
    }
    if moved > 0 {
        lines.push(format!("Moved {moved} from {} to {}.", from.display(), to.display()));
    }
    if !stayed.is_empty() {
        lines.push(format!("Stayed in {} (the name is taken in {}): {}.", from.display(), to.display(), stayed.join(", ")));
    }
    failed
}

fn layout_bases(game_dir: &Path) -> Vec<PathBuf> {
    let mut bases = vec![game_dir.join(DIR), game_dir.join("mods")];
    if let Some(s) = save_base(game_dir) {
        bases.insert(0, s);
    }
    bases
}

/// flip_folders for Set up and Play, which wait until every folder has changed: Err (what failed and what to do) while one has not.
pub fn flip_folders_or_stop(game_dir: &Path) -> Result<Vec<String>, String> {
    let lines = flip_folders(game_dir);
    if layout_bases(game_dir).iter().all(|b| crate::layout::is_flipped(b)) {
        return Ok(lines);
    }
    Err(format!("{} Each update now keeps its own saves and mods, and these folders have to change first: close the game, Explorer \
                 windows and any program that may have files in them open (OneDrive, an antivirus scan), then try again.",
                lines.join(" ")))
}

/// Files and bytes under `dir` (links not followed), stopping past the limits.
fn measure(dir: &Path) -> (u64, u64) {
    let (mut files, mut bytes) = (0u64, 0u64);
    let mut stack = vec![dir.to_path_buf()];
    while let Some(d) = stack.pop() {
        let Ok(rd) = fs::read_dir(&d) else { continue };
        for e in rd.flatten() {
            let Ok(ft) = e.file_type() else { continue };
            if ft.is_dir() {
                stack.push(e.path());
            } else if ft.is_file() {
                files += 1;
                bytes += e.metadata().map(|m| m.len()).unwrap_or(0);
                if files > MAX_FILES || bytes > MAX_BYTES {
                    return (files, bytes);
                }
            }
        }
    }
    (files, bytes)
}

/// Copies the folder `from` to `to` (which must not exist). Links are not copied.
fn copy_tree(from: &Path, to: &Path) -> Result<(), String> {
    fs::create_dir_all(to).map_err(|e| format!("Could not create {}: {e}", to.display()))?;
    for e in fs::read_dir(from).map_err(|e| format!("Could not read {}: {e}", from.display()))?.flatten() {
        let ft = e.file_type().map_err(|e| e.to_string())?;
        let dst = to.join(e.file_name());
        if ft.is_dir() {
            copy_tree(&e.path(), &dst)?;
        } else if ft.is_file() {
            fs::copy(e.path(), &dst).map_err(|err| format!("Could not copy {}: {err}", e.path().display()))?;
        }
    }
    Ok(())
}

/// "2026-12-05_18-40-20" (UTC) for seconds since 1970.
fn stamp(secs: u64) -> String {
    let days = (secs / 86400) as i64;
    let rem = secs % 86400;
    // civil from days (Howard Hinnant's algorithm)
    let z = days + 719_468;
    let era = z.div_euclid(146_097);
    let doe = z.rem_euclid(146_097);
    let yoe = (doe - doe / 1460 + doe / 36_524 - doe / 146_096) / 365;
    let doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    let mp = (5 * doy + 2) / 153;
    let d = doy - (153 * mp + 2) / 5 + 1;
    let m = if mp < 10 { mp + 3 } else { mp - 9 };
    let y = yoe + era * 400 + i64::from(m <= 2);
    format!("{y:04}-{m:02}-{d:02}_{:02}-{:02}-{:02}", rem / 3600, rem % 3600 / 60, rem % 60)
}

/// The backups in save-backups/, newest first. Folders without a readable backup.json are not the launcher's and are left out.
pub fn list(game_dir: &Path) -> Vec<Backup> {
    let mut v: Vec<Backup> = fs::read_dir(backups_dir(game_dir))
        .map(|rd| {
            rd.flatten()
                .filter(|e| e.path().is_dir())
                .filter_map(|e| {
                    let b: Backup = serde_json::from_slice(&fs::read(e.path().join(META)).ok()?).ok()?;
                    Some(Backup { name: e.file_name().to_string_lossy().into_owned(), ..b })
                })
                .collect()
        })
        .unwrap_or_default();
    v.sort_by(|a, b| b.made_at.cmp(&a.made_at).then_with(|| b.name.cmp(&a.name)));
    v
}

pub fn info(game_dir: &Path) -> Info {
    let root = save_root(game_dir);
    let elsewhere = std::env::var_os("APPDATA")
        .filter(|_| cfg!(windows))
        .map(|a| PathBuf::from(a).join("FortunesWeaveRecompPC").join("save"))
        .filter(|d| !users(d).is_empty())
        .filter(|d| root.as_ref().is_some_and(|r| fs::canonicalize(r).ok() != fs::canonicalize(d).ok()))
        .map(|d| d.to_string_lossy().into_owned());
    Info {
        elsewhere,
        root_exists: root.as_ref().is_some_and(|r| r.is_dir()),
        root: root.map(|r| r.to_string_lossy().into_owned()),
        backups_dir: backups_dir(game_dir).to_string_lossy().into_owned(),
        backups: list(game_dir),
        auto_error: AUTO_ERROR.lock().unwrap().clone(),
    }
}

/// Copies the save folder into a new backup. Err when there is nothing to back up or it cannot be copied.
pub fn backup(game_dir: &Path, reason: &str, version: &str) -> Result<Backup, String> {
    let root = save_root(game_dir).ok_or("The save folder is not known: set Save folder in Settings.")?;
    if !root.is_dir() {
        return Err(format!("There are no saves yet ({} does not exist).", root.display()));
    }
    apart(&root, game_dir)?;
    let (files, bytes) = measure(&root);
    if files == 0 {
        return Err("There are no saves yet: the save folder is empty.".into());
    }
    if files > MAX_FILES || bytes > MAX_BYTES {
        return Err(format!("The save folder {} is too large to back up (over 2 GB or 100,000 files): check Save folder in Settings.", root.display()));
    }
    let made_at = now();
    let dir = backups_dir(game_dir);
    fs::create_dir_all(&dir).map_err(|e| format!("Could not create {}: {e}", dir.display()))?;
    let base = format!("{}_{reason}", stamp(made_at));
    let mut name = base.clone();
    let mut n = 2;
    while dir.join(&name).exists() || dir.join(format!(".{name}.tmp")).exists() {
        name = format!("{base}-{n}");
        n += 1;
    }
    // copied under a hidden name first, so a backup cut short (the PC turned off) never looks complete
    let tmp = dir.join(format!(".{name}.tmp"));
    let b = Backup { name: name.clone(), made_at, reason: reason.into(), version: version.into(), files, bytes };
    let r = copy_tree(&root, &tmp.join("save"))
        .and_then(|_| fs::write(tmp.join(META), serde_json::to_vec_pretty(&b).unwrap_or_default()).map_err(|e| e.to_string()))
        .and_then(|_| fs::rename(&tmp, dir.join(&name)).map_err(|e| e.to_string()));
    if let Err(e) = r {
        let _ = fs::remove_dir_all(&tmp);
        return Err(format!("Could not back up the saves: {e}"));
    }
    *AUTO_ERROR.lock().unwrap() = None; // backups work again
    Ok(b)
}

/// Removes the oldest automatic backups past AUTO_KEEP, and copies left from a backup that was cut short.
fn prune(game_dir: &Path) {
    let dir = backups_dir(game_dir);
    for e in fs::read_dir(&dir).into_iter().flatten().flatten() {
        let n = e.file_name().to_string_lossy().into_owned();
        // left by a backup cut short; one younger than an hour may still be running (another launcher window)
        let old = e.metadata().and_then(|m| m.modified()).ok().and_then(|m| m.elapsed().ok()).is_some_and(|a| a.as_secs() > 3600);
        if n.starts_with('.') && n.ends_with(".tmp") && old {
            let _ = fs::remove_dir_all(e.path());
        }
    }
    let auto: Vec<Backup> = list(game_dir).into_iter().filter(|b| AUTO_REASONS.contains(&b.reason.as_str())).collect();
    for b in auto.iter().skip(AUTO_KEEP) {
        let _ = fs::remove_dir_all(dir.join(&b.name));
    }
}

/// Why an automatic backup is due before Play, or None.
pub fn due(game_dir: &Path, exe: &Path, version: &str) -> Option<&'static str> {
    let last = list(game_dir).into_iter().find(|b| AUTO_REASONS.contains(&b.reason.as_str()))?;
    let built = crate::setup::built_at(game_dir, exe).and_then(|m| m.duration_since(UNIX_EPOCH).ok()).map_or(0, |d| d.as_secs());
    if last.version != version {
        Some("update")
    } else if built > last.made_at && built <= now() + 60 {
        // (an exe dated in the future, by a clock that was off, would make a backup at every Play and push the good ones out)
        Some("setup")
    } else if now().saturating_sub(last.made_at) >= DAILY {
        Some("daily")
    } else {
        None
    }
}

/// The automatic backup before Play: made when due (or when there is none yet and there are saves), then old ones pruned.
/// Ok(None): none was due. Never stops Play: the caller only logs an Err.
pub fn auto_backup(game_dir: &Path, exe: &Path, version: &str) -> Result<Option<Backup>, String> {
    let has_auto = list(game_dir).iter().any(|b| AUTO_REASONS.contains(&b.reason.as_str()));
    let reason = if has_auto { due(game_dir, exe, version) } else { Some("first") };
    let Some(reason) = reason else { return Ok(None) };
    let root = save_root(game_dir);
    if !root.as_ref().is_some_and(|r| r.is_dir() && fs::read_dir(r).map(|mut d| d.next().is_some()).unwrap_or(false)) {
        return Ok(None); // no saves yet
    }
    let b = backup(game_dir, reason, version).inspect_err(|e| *AUTO_ERROR.lock().unwrap() = Some(e.clone()))?;
    prune(game_dir);
    Ok(Some(b))
}

/// Replaces the save folder with a copy of `from` (a folder holding account/ ...). The old one is moved aside first and put back if
/// the copy fails.
fn replace_root(root: &Path, from: &Path) -> Result<(), String> {
    let parent = root.parent().ok_or("The save folder has no parent folder.")?;
    fs::create_dir_all(parent).map_err(|e| format!("Could not create {}: {e}", parent.display()))?;
    let leaf = root.file_name().map(|n| n.to_string_lossy().into_owned()).unwrap_or_else(|| "save".into());
    let new = parent.join(format!(".{leaf}.oc-new"));
    // the current saves are moved aside under a name of their own: one left by an earlier replace that failed may still be the only
    // copy of something, so it is never reused or deleted here
    let mut old = parent.join(format!(".{leaf}.oc-old-{}", now()));
    let mut n = 2;
    while old.exists() {
        old = parent.join(format!(".{leaf}.oc-old-{}-{n}", now()));
        n += 1;
    }
    let _ = fs::remove_dir_all(&new);
    if let Err(e) = copy_tree(from, &new) {
        let _ = fs::remove_dir_all(&new);
        return Err(e);
    }
    let had = root.exists();
    if had {
        fs::rename(root, &old).map_err(|e| {
            let _ = fs::remove_dir_all(&new);
            format!("Could not move the current saves aside (is a file in it open?): {e}")
        })?;
    }
    if let Err(e) = fs::rename(&new, root) {
        let _ = fs::remove_dir_all(&new);
        if had && fs::rename(&old, root).is_err() {
            return Err(format!("Could not put the saves in place ({e}), nor the old ones back: they are in {}. Move that folder back to {} by hand.", old.display(), root.display()));
        }
        return Err(format!("Could not put the saves in place: {e}"));
    }
    if had {
        let _ = fs::remove_dir_all(&old);
    }
    Ok(())
}

/// A safety copy of the current saves before they are replaced; nothing to copy is fine (no saves yet).
fn safety(game_dir: &Path, reason: &str, version: &str) -> Result<Option<Backup>, String> {
    let root = save_root(game_dir).ok_or("The save folder is not known: set Save folder in Settings.")?;
    if !root.is_dir() || measure(&root).0 == 0 {
        return Ok(None);
    }
    backup(game_dir, reason, version).map(Some)
}

/// Puts the backup `name` back as the save folder, after a safety copy of the current saves. Returns that copy.
fn may_replace() -> Result<Replacing, String> {
    let g = Replacing::take()?;
    if game_running_anywhere() {
        return Err("ObeliskChamber.exe is running: close the game first, then change the saves.".into());
    }
    Ok(g)
}

pub fn restore(game_dir: &Path, name: &str, version: &str) -> Result<Option<Backup>, String> {
    if name.is_empty() || name.starts_with('.') || name.contains(['/', '\\', ':']) {
        return Err("No such backup.".into());
    }
    let _g = may_replace()?;
    let src = backups_dir(game_dir).join(name).join("save");
    // account saves are files below account/ (an empty account/ would replace the saves with nothing)
    if measure(&src.join("account")).0 == 0 {
        return Err("That backup holds no saves.".into());
    }
    let root = save_root(game_dir).ok_or("The save folder is not known: set Save folder in Settings.")?;
    apart(&root, game_dir)?;
    let kept = safety(game_dir, "before-restore", version)?;
    replace_root(&root, &src)?;
    Ok(kept)
}

/// The save folder inside what the player picked for Import: the folder itself when it holds account/, its save/ (a game folder),
/// or the parent of a picked account/ folder.
pub fn find_import_root(picked: &Path) -> Option<PathBuf> {
    if picked.join("account").is_dir() {
        return Some(picked.to_path_buf());
    }
    if picked.join("save").join("account").is_dir() {
        return Some(picked.join("save"));
    }
    if picked.file_name().is_some_and(|n| n.eq_ignore_ascii_case("account")) {
        return picked.parent().map(Path::to_path_buf);
    }
    None
}

/// The user folders below account/ (folders whose name is 32 hex digits).
fn users(root: &Path) -> Vec<String> {
    let mut v: Vec<String> = fs::read_dir(root.join("account"))
        .into_iter()
        .flatten()
        .flatten()
        .filter(|e| e.path().is_dir())
        .map(|e| e.file_name().to_string_lossy().into_owned())
        .filter(|n| n.len() == 32 && n.bytes().all(|b| b.is_ascii_hexdigit()))
        .collect();
    v.sort();
    v
}

/// Imports the saves of another install as this one's save folder, after a safety copy of the current saves. The import's account
/// save must be the game's own user (DEFAULT_USER, or the one this save folder already has): saves of another user id would not be
/// found by the game, so they are refused with the reason rather than copied in.
pub fn import(game_dir: &Path, picked: &Path, version: &str) -> Result<Option<Backup>, String> {
    let src = find_import_root(picked).ok_or(
        "No saves found there. Pick the save folder of the other install (the folder that holds account), or that install's folder if its saves are in save inside it.",
    )?;
    let root = save_root(game_dir).ok_or("The save folder is not known: set Save folder in Settings.")?;
    apart(&root, game_dir)?;
    let _g = may_replace()?;
    let same = |a: &Path, b: &Path| match (fs::canonicalize(a), fs::canonicalize(b)) {
        (Ok(x), Ok(y)) => x == y,
        _ => false,
    };
    if same(&src, &root) || src.starts_with(&root) || same(&src, &backups_dir(game_dir)) {
        return Err("That is this install's own save folder.".into());
    }
    let theirs = users(&src);
    if theirs.is_empty() {
        return Err("No account saves found in that folder (account has no user folder).".into());
    }
    let ours = users(&root);
    let expected = if ours.len() == 1 { ours[0].clone() } else { DEFAULT_USER.to_string() };
    let custom_uid = crate::mods::game_setting(game_dir, "account", "uid").is_some_and(|v| !v.trim().is_empty());
    if !custom_uid && !theirs.iter().any(|u| u.eq_ignore_ascii_case(&expected)) {
        return Err(format!(
            "Those saves belong to another user id ({}), which this game does not use ({expected}), so it would not find them.",
            theirs.join(", ")
        ));
    }
    let (files, bytes) = measure(&src);
    if files > MAX_FILES || bytes > MAX_BYTES {
        return Err("That folder is too large to be a save folder (over 2 GB or 100,000 files).".into());
    }
    let kept = safety(game_dir, "before-import", version)?;
    replace_root(&root, &src)?;
    Ok(kept)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn tmp(tag: &str) -> PathBuf {
        let d = std::env::temp_dir().join(format!("oc-saves-{tag}-{}", std::process::id()));
        let _ = fs::remove_dir_all(&d);
        fs::create_dir_all(&d).unwrap();
        d
    }

    fn put(p: &Path, text: &str) {
        fs::create_dir_all(p.parent().unwrap()).unwrap();
        fs::write(p, text).unwrap();
    }

    /// restore and import share one process-wide guard (REPLACING): tests that run them must not overlap, or one is refused
    fn one_replace_at_a_time() -> std::sync::MutexGuard<'static, ()> {
        static ONE: std::sync::Mutex<()> = std::sync::Mutex::new(());
        ONE.lock().unwrap_or_else(|e| e.into_inner())
    }

    #[test]
    #[cfg(not(windows))]
    fn checks_at_the_same_time_do_not_find_each_other() {
        let checks: Vec<_> = (0..4).map(|_| std::thread::spawn(game_running_anywhere)).collect();
        assert!(checks.into_iter().all(|c| !c.join().unwrap()));
    }

    #[test]
    fn stamps_are_utc_dates() {
        assert_eq!(stamp(0), "1970-01-01_00-00-00");
        assert_eq!(stamp(1_796_582_420), "2026-12-06_18-40-20");
        assert_eq!(stamp(951_782_400), "2000-02-29_00-00-00");
    }

    #[test]
    fn save_root_follows_the_ini() {
        let g = tmp("root");
        put(&g.join("ObeliskChamber.ini"), "[fs]\nsave_dir = save\n");
        assert_eq!(save_root(&g), Some(g.join("save")));
        let abs = g.join("elsewhere");
        put(&g.join("ObeliskChamber.ini"), &format!("[fs]\nsave_dir = {}\n", abs.display()));
        assert_eq!(save_root(&g), Some(abs));
        if !cfg!(windows) {
            put(&g.join("ObeliskChamber.ini"), "[fs]\nsave_dir = Z:/home/me/s\n");
            assert_eq!(save_root(&g), Some(PathBuf::from("/home/me/s")));
            put(&g.join("ObeliskChamber.ini"), "[fs]\nsave_dir =\n");
            assert_eq!(save_root(&g), None);
        }
        let _ = fs::remove_dir_all(&g);
    }

    fn main_131072(g: &Path) {
        let mut h = vec![0u8; 0x60];
        h[..4].copy_from_slice(b"NSO0");
        h[0x40..0x54].copy_from_slice(&[0xDB, 0x93, 0xB0, 0x12, 0x5F, 0x48, 0x50, 0x60, 0x1D, 0x61, 0xC3, 0xED, 0xDE, 0x01, 0x2F, 0x8E, 0xB2, 0xEC, 0xFE, 0x77]);
        fs::create_dir_all(g.join("exefs")).unwrap();
        fs::write(g.join("exefs").join("main"), &h).unwrap();
    }

    const OLD: &str = "DB93B0125F4850601D61C3EDDE012F8EB2ECFE77";

    fn linux_131072_folder(name: &str) -> PathBuf {
        let g = tmp(name);
        main_131072(&g);
        put(&g.join("ObeliskChamber.ini"), &format!("[fs]\nsave_dir = save\nexefs = {}\n", crate::dump::game_path(&g.join("exefs"))));
        for b in ["save", "save-backups", "mods"] {
            put(&g.join(format!("{b}.layout")), "flipped");
        }
        put(&g.join("shader_cache/setup.json"), &format!(r#"{{"build":"{OLD}","versions":{{"{OLD}":{{}}}}}}"#));
        g
    }

    #[test]
    #[cfg(not(windows))]
    fn linux_131072_items_in_the_plain_folders_move_once() {
        let g = linux_131072_folder("linuxfix");
        assert_eq!(misplaced_131072(&g), None); // nothing there
        // what launcher 0.5.0 put in the plain folders: an imported save, a backup, two mods (one also in mods-131072)
        put(&g.join("save/account").join(DEFAULT_USER).join("000/Auto"), "imported");
        put(&g.join(format!("save/account/{DEFAULT_USER}.meta")), "size=1\n");
        put(&g.join("save-backups/2026-12-20_10-00-00_manual/save/x"), "b");
        put(&g.join("mods/A/romfs/a"), "a");
        put(&g.join("mods/B/romfs/b"), "new b");
        put(&g.join("mods-131072/B/romfs/b"), "old b");
        fs::create_dir_all(g.join("save-131072/account")).unwrap(); // the game made it, no saves yet
        assert_eq!(misplaced_131072(&g), Some(Misplaced { saves: true, saves_stay: false, backups: 1, mods: 2 }));
        let lines = flip_folders(&g);
        assert_eq!(fs::read_to_string(g.join("save-131072/account").join(DEFAULT_USER).join("000/Auto")).unwrap(), "imported");
        assert!(g.join(format!("save-131072/account/{DEFAULT_USER}.meta")).is_file(), "the save folder moves whole");
        assert!(g.join("save-backups-131072/2026-12-20_10-00-00_manual/save/x").is_file());
        assert!(g.join("mods-131072/A/romfs/a").is_file());
        assert_eq!(fs::read_to_string(g.join("mods-131072/B/romfs/b")).unwrap(), "old b", "never overwritten");
        assert_eq!(fs::read_to_string(g.join("mods/B/romfs/b")).unwrap(), "new b");
        assert!(lines.iter().any(|l| l.contains("Stayed in") && l.contains('B')));
        assert!(g.join(LINUX_FIX_MARKER).is_file());
        // once only: a mod put in the plain folder later stays there
        put(&g.join("mods/C/romfs/c"), "c");
        assert!(flip_folders(&g).is_empty());
        assert!(g.join("mods/C/romfs/c").is_file());
        // 1.2.0 was set up in this run folder too: the plain folders are 1.2.0's, nothing moves, and it is not looked at again
        let h = linux_131072_folder("linux120");
        put(&h.join("shader_cache/setup.json"), &format!(r#"{{"build":"{OLD}","versions":{{"BDE67CF40E0FE77113188F3AA9D01DD545C6B536":{{}}}}}}"#));
        put(&h.join("mods/A/romfs/a"), "a");
        assert!(flip_folders(&h).is_empty());
        assert!(h.join("mods/A/romfs/a").is_file() && !h.join("mods-131072").exists() && h.join(LINUX_FIX_MARKER).is_file());
        // a setup.json naming no build (an older release, a translation that stopped): cannot be told, nothing moves
        let u = linux_131072_folder("linuxunknown");
        put(&u.join("shader_cache/setup.json"), r#"{"complete":false,"versions":{}}"#);
        put(&u.join("mods/A/romfs/a"), "a");
        assert!(flip_folders(&u).is_empty());
        assert!(u.join("mods/A/romfs/a").is_file() && u.join(LINUX_FIX_MARKER).is_file());
        // nothing found at the first check: never looked at again, so a mod put in the plain folder later (for 1.2.0) stays
        let n = linux_131072_folder("linuxnothing");
        assert!(flip_folders(&n).is_empty() && n.join(LINUX_FIX_MARKER).is_file());
        put(&n.join("mods/A/romfs/a"), "a");
        assert!(flip_folders(&n).is_empty());
        assert!(n.join("mods/A/romfs/a").is_file() && !n.join("mods-131072").exists());
        // a linked plain mods folder points outside the run folder: nothing is moved out of it
        let l = linux_131072_folder("linuxlinked");
        put(&l.join("other/A/romfs/a"), "a");
        std::os::unix::fs::symlink(l.join("other"), l.join("mods")).unwrap();
        flip_folders(&l);
        assert!(l.join("other/A/romfs/a").is_file() && !l.join("mods-131072").exists());
        // saves stay when 131072's folder holds saves already; a linked file in mods-131072 is content, not an empty folder
        let k = linux_131072_folder("linuxstay");
        put(&k.join("save/account").join(DEFAULT_USER).join("000/Auto"), "imported");
        put(&k.join("save-131072/account").join(DEFAULT_USER).join("000/Auto"), "played");
        put(&k.join("mods/L/romfs/x"), "plain");
        put(&k.join("elsewhere/x"), "shared");
        fs::create_dir_all(k.join("mods-131072/L")).unwrap();
        std::os::unix::fs::symlink(k.join("elsewhere"), k.join("mods-131072/L/romfs")).unwrap();
        assert_eq!(misplaced_131072(&k), Some(Misplaced { saves: false, saves_stay: true, backups: 0, mods: 1 }));
        flip_folders(&k);
        assert_eq!(fs::read_to_string(k.join("save/account").join(DEFAULT_USER).join("000/Auto")).unwrap(), "imported");
        assert_eq!(fs::read_to_string(k.join("save-131072/account").join(DEFAULT_USER).join("000/Auto")).unwrap(), "played");
        assert!(k.join("mods/L/romfs/x").is_file() && k.join("mods-131072/L/romfs").is_symlink());
        // a save folder outside the run folder (maybe shared with another install) is never offered
        let s2 = linux_131072_folder("linuxshared");
        let shared = tmp("linuxshared_saves");
        put(&s2.join("ObeliskChamber.ini"), &format!("[fs]\nsave_dir = {}\nexefs = exefs\n", shared.join("save").display()));
        put(&shared.join("save/account").join(DEFAULT_USER).join("000/Auto"), "theirs");
        put(&shared.join("save.layout"), "flipped");
        assert_eq!(misplaced_131072(&s2), None);
        flip_folders(&s2);
        assert!(shared.join("save/account").join(DEFAULT_USER).join("000/Auto").is_file() && !shared.join("save-131072").exists());
        for d in [g, h, u, n, l, k, s2, shared] {
            let _ = fs::remove_dir_all(&d);
        }
    }

    #[test]
    fn save_pages_follow_the_set_up_version() {
        let g = tmp("version");
        put(&g.join("ObeliskChamber.ini"), "[fs]\nsave_dir = save\nexefs = exefs\n");
        assert_eq!(save_root(&g), Some(g.join("save")));          // no main yet: the newest update's folder
        let mut h = vec![0u8; 0x60];
        h[..4].copy_from_slice(b"NSO0");
        h[0x40..0x54].copy_from_slice(&[0xBD, 0xE6, 0x7C, 0xF4, 0x0E, 0x0F, 0xE7, 0x71, 0x13, 0x18, 0x8F, 0x3A, 0xA9, 0xD0, 0x1D, 0xD5, 0x45, 0xC6, 0xB5, 0x36]);
        fs::create_dir_all(g.join("exefs")).unwrap();
        fs::write(g.join("exefs").join("main"), &h).unwrap();
        assert_eq!(save_root(&g), Some(g.join("save")));           // 1.2.0, the newest: the folder as it is
        assert_eq!(backups_dir(&g), g.join("save-backups"));
        h[0x40..0x54].copy_from_slice(&[0xDB, 0x93, 0xB0, 0x12, 0x5F, 0x48, 0x50, 0x60, 0x1D, 0x61, 0xC3, 0xED, 0xDE, 0x01, 0x2F, 0x8E, 0xB2, 0xEC, 0xFE, 0x77]);
        fs::write(g.join("exefs").join("main"), &h).unwrap();      // 131072: its own folders
        assert_eq!(save_root(&g), Some(g.join("save-131072")));
        assert_eq!(backups_dir(&g), g.join("save-backups-131072"));
        assert_eq!(crate::mods::mods_root(&g), g.join("mods-131072"));
        // Play writes absolute paths; on Linux as the game sees them under Wine (Z:/home/...): still 131072's folders
        let abs = crate::dump::game_path(&g.join("exefs"));
        put(&g.join("ObeliskChamber.ini"), &format!("[fs]\nsave_dir = save\nexefs = {abs}\n"));
        assert_eq!(save_root(&g), Some(g.join("save-131072")));
        assert_eq!(backups_dir(&g), g.join("save-backups-131072"));
        assert_eq!(crate::mods::mods_root(&g), g.join("mods-131072"));
        h[0x41] = 0;                                               // an unknown build: as the newest
        fs::write(g.join("exefs").join("main"), &h).unwrap();
        assert_eq!(save_root(&g), Some(g.join("save")));
        let _ = fs::remove_dir_all(&g);
    }

    #[test]
    fn automatic_backups_are_made_when_due_and_pruned() {
        let g = tmp("auto");
        put(&g.join("ObeliskChamber.ini"), "[fs]\nsave_dir = save\n");
        let exe = g.join("ObeliskChamber.exe");
        put(&exe, "MZ");
        // no saves yet: nothing
        assert_eq!(auto_backup(&g, &exe, "0.3.6").unwrap(), None);
        put(&g.join("save/account").join(DEFAULT_USER).join("000/Auto"), "a");
        let b = auto_backup(&g, &exe, "0.3.6").unwrap().unwrap();
        assert_eq!((b.reason.as_str(), b.files), ("first", 1));
        assert_eq!(fs::read_to_string(backups_dir(&g).join(&b.name).join("save/account").join(DEFAULT_USER).join("000/Auto")).unwrap(), "a");
        // nothing changed: none due
        assert_eq!(auto_backup(&g, &exe, "0.3.6").unwrap(), None);
        // Set up has run since, without a new exe (a mod swap)
        let done = g.join("build").join("done.json");
        put(&done, "{}");
        let later = std::time::SystemTime::now() + std::time::Duration::from_secs(5);
        fs::File::options().write(true).open(&done).unwrap().set_modified(later).unwrap();
        assert_eq!(due(&g, &exe, "0.3.6"), Some("setup"));
        fs::remove_file(&done).unwrap();
        // a new launcher version
        assert_eq!(auto_backup(&g, &exe, "0.3.7").unwrap().unwrap().reason, "update");
        // pruned to AUTO_KEEP; the player's own stay
        let manual = backup(&g, "manual", "0.3.7").unwrap();
        for i in 0..AUTO_KEEP + 2 {
            auto_backup(&g, &exe, &format!("1.0.{i}")).unwrap().unwrap();
        }
        let all = list(&g);
        assert_eq!(all.iter().filter(|b| AUTO_REASONS.contains(&b.reason.as_str())).count(), AUTO_KEEP);
        assert!(all.iter().any(|b| b.name == manual.name));
        let _ = fs::remove_dir_all(&g);
    }

    #[test]
    fn restore_keeps_a_safety_copy_and_replaces_the_whole_folder() {
        let _one = one_replace_at_a_time();
        let g = tmp("restore");
        put(&g.join("ObeliskChamber.ini"), "[fs]\nsave_dir = save\n");
        let user = g.join("save/account").join(DEFAULT_USER);
        put(&user.join("000/Auto"), "old");
        let b = backup(&g, "manual", "v").unwrap();
        put(&user.join("000/Auto"), "new");
        put(&user.join("001/Auto"), "later slot");
        let kept = restore(&g, &b.name, "v").unwrap().unwrap();
        assert_eq!(kept.reason, "before-restore");
        assert_eq!(fs::read_to_string(user.join("000/Auto")).unwrap(), "old");
        assert!(!user.join("001").exists(), "a restore is not a merge");
        assert_eq!(fs::read_to_string(backups_dir(&g).join(&kept.name).join("save/account").join(DEFAULT_USER).join("001/Auto")).unwrap(), "later slot");
        assert!(restore(&g, "../x", "v").is_err());
        // a backup whose account/ is there but empty (other files beside it) holds no saves: refused, the saves stay
        let empty = backups_dir(&g).join("empty");
        fs::create_dir_all(empty.join("save/account")).unwrap();
        put(&empty.join("save/note.txt"), "x");
        assert!(restore(&g, "empty", "v").is_err());
        assert_eq!(fs::read_to_string(user.join("000/Auto")).unwrap(), "old");
        let _ = fs::remove_dir_all(&g);
    }

    #[test]
    fn import_finds_the_save_folder_and_checks_the_user() {
        let _one = one_replace_at_a_time();
        let g = tmp("import");
        put(&g.join("ObeliskChamber.ini"), "[fs]\nsave_dir = save\n");
        let other = tmp("import-src");
        put(&other.join("save/account").join(DEFAULT_USER).join("000/Auto"), "theirs");
        put(&other.join(format!("save/account/{DEFAULT_USER}.meta")), "size=1\n");
        assert_eq!(find_import_root(&other), Some(other.join("save")));
        assert_eq!(find_import_root(&other.join("save/account")), Some(other.join("save")));
        assert_eq!(find_import_root(&g), None);
        // no saves here yet: nothing to keep
        assert_eq!(import(&g, &other, "v").unwrap(), None);
        assert_eq!(fs::read_to_string(g.join("save/account").join(DEFAULT_USER).join("000/Auto")).unwrap(), "theirs");
        assert!(g.join(format!("save/account/{DEFAULT_USER}.meta")).is_file());
        assert!(other.join("save/account").join(DEFAULT_USER).join("000/Auto").is_file(), "the source is untouched");
        // another user id is refused
        let stranger = tmp("import-stranger");
        put(&stranger.join("account/0123456789abcdef0123456789abcdef/000/Auto"), "x");
        assert!(import(&g, &stranger, "v").unwrap_err().contains("another user id"));
        // its own save folder is refused
        assert!(import(&g, &g.join("save"), "v").is_err());
        for d in [&g, &other, &stranger] {
            let _ = fs::remove_dir_all(d);
        }
    }
}
