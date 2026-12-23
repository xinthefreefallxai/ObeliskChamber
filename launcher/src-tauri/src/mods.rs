//! The launcher's Mods page: the installed mods as the game finds them, their parts, their RomFS clashes, and the changes a player
//! makes to them (switch a part on or off, change which mod wins, delete, open the folder).
//!
//! Ported in idea and layout from metrist38/fefw-recomp #272 and #286 (launcher mod manager, GPL-3, as this project), with our rules
//! in place of theirs, so the page always shows what the game will do:
//! - Mods are found as the runtime finds them (runtime/src/services/common.cpp find_mods, and Set up's fefw_build.py find_mod_dirs): a
//!   folder below mods/ (up to 4 levels) holding romfs/ or exefs/; a name starting with `-` or `_` is off, `.` is hidden; a 16-digit
//!   folder named after another title is skipped.
//! - A part is switched on or off in the mod's own mod.ini (`romfs = on|off`, `exefs = on|off`), as the game's Mods menu does
//!   (common.cpp mods_set). Folders are not renamed for that, so a pack stays the same for an emulator.
//! - When two mods have the same RomFS file, `[fs] mod_priority` decides (src/services/fs.cpp): `first` (the default, as Eden) uses the
//!   mod whose path sorts first by name bytes; `last` the one sorted last ignoring case. Names match ignoring ASCII case unless
//!   `[fs] mod_name_case = exact`.
//! - Changing which mod wins renames the top-level mod folders to `NN-name` (two digits and a hyphen), the order Eden also uses, so a
//!   pack reordered here wins the same way there. Only a prefix of exactly that shape is ever taken off a name.
//! Nothing here runs while the game or Set up is running: the game holds the mods' files open and reads mod.ini at its start.

use std::collections::{BTreeMap, HashMap};
use std::fs;
use std::path::{Component, Path, PathBuf};
use std::sync::{Mutex, MutexGuard};

use serde::Serialize;

const MAX_DEPTH: usize = 4;
const REORDER_TMP: &str = ".oc-reorder-";

/// One change to the mods folder at a time (two windows, a double click).
static WRITE: Mutex<()> = Mutex::new(());
pub fn write_lock() -> MutexGuard<'static, ()> {
    WRITE.lock().unwrap_or_else(|e| e.into_inner())
}

/// The same lock, or None while someone holds it.
pub fn try_write_lock() -> Option<MutexGuard<'static, ()>> {
    match WRITE.try_lock() {
        Ok(g) => Some(g),
        Err(std::sync::TryLockError::Poisoned(e)) => Some(e.into_inner()),
        Err(std::sync::TryLockError::WouldBlock) => None,
    }
}

#[derive(Serialize, Clone, Default)]
pub struct ModEntry {
    /// The path below mods/ with `/` between folders: what the game logs and sorts by.
    pub folder: String,
    /// The mod's own name (mod.json "name"), else the folder's name without the launcher's `NN-` order prefix.
    pub name: String,
    pub version: Option<String>,
    pub author: Option<String>,
    pub description: Option<String>,
    /// thumb.png / thumb.jpg / thumb.webp next to romfs/, as a data: URL (at most 2 MiB).
    pub thumb: Option<String>,
    pub top_level: bool,
    /// Off by its name (`-` or `_` first), or by a parent folder's name: the game leaves the whole folder out.
    pub off_by_name: bool,
    /// Off by a parent folder's name only: switching the mod on here can't help (the parent has to be renamed).
    pub off_by_parent: bool,
    pub has_romfs: bool,
    pub has_exefs: bool,
    pub romfs_on: bool,
    pub exefs_on: bool,
    /// exefs/ patch files (.ips, .ips32, .pchtxt): Set up builds them into the game.
    pub patches: u32,
    /// exefs/ code mods (.dll), loaded when the game starts if [fs] dll_mods is on.
    pub dlls: u32,
    /// exefs/ .sites files (code hooks Set up lifts).
    pub sites: u32,
    /// Why the last Set up left the mod's code patches out (its record, exefs_mods.txt).
    pub left_out: Option<String>,
    /// Why Set up leaves the mod's hooks out (setup.rs mod_sites, judged now against the main of the last Set up).
    pub hooks_left_out: Option<String>,
    pub romfs_files: u64,
    pub bytes: u64,
    /// Installed from the Browse tab (source.json): the GameBanana mod, its page, and the date of the version installed.
    pub gamebanana_id: Option<String>,
    pub page_url: Option<String>,
    pub source_updated: Option<u64>,
    /// The GameBanana file installed (source.json file_id), for Update.
    pub source_file_id: Option<String>,
}

#[derive(Serialize, Clone)]
pub struct Clash {
    pub winner: String,
    pub loser: String,
    pub files: u32,
    /// Up to 20 of the paths, the game's spelling.
    pub examples: Vec<String>,
}

#[derive(Serialize)]
pub struct Snapshot {
    pub mods_dir: String,
    pub mods: Vec<ModEntry>,
    pub clashes: Vec<Clash>,
    /// `first` or `last` ([fs] mod_priority).
    pub priority: String,
    pub exact_case: bool,
    pub dll_mods: bool,
    /// `[mods] exefs_order` as Set up reads it: `case_sensitive` (name bytes) or `ignore_case` (name ignoring case, the default); the
    /// values from before, `eden` and `lower`, read as those two.
    pub exefs_order: String,
    /// Folders left over from a reorder or an install over a mod that did not finish, given their names back when the page was read.
    pub recovered: u32,
    /// What became of the code mods the last time the game ran (ObeliskChamber_mods.json), if it ran with any.
    pub last_run: Option<LastRun>,
}

/// The runtime's ObeliskChamber_mods.json (runtime/src/services/mods_dll.cpp write_status, `[fs] mod_status`): what became of each
/// code mod DLL the last time the game started, written next to ObeliskChamber.exe.
pub const STATUS_FILE: &str = "ObeliskChamber_mods.json";

#[derive(Serialize, serde::Deserialize, Clone, Default, Debug, PartialEq)]
#[serde(default)]
pub struct DllRun {
    /// The mod's folder below mods/ (ModEntry::folder).
    #[serde(rename = "mod")]
    pub mod_folder: String,
    pub dll: String,
    /// The DLL's size and last write time (seconds since 1970) when the game loaded it; 0 from a runtime that did not record them.
    pub size: u64,
    pub mtime: u64,
    /// load_error, not_code_mod, declined_early, loaded (not started yet), declined_init, started
    pub state: String,
    /// load_error: the Windows error code
    pub error: u64,
    /// declined_*: what the mod's nxmod_early / nxmod_init returned
    pub code: i64,
    pub hooks: u64,
    /// hooks at sites this build of the game was not lifted with: they never run
    pub bad_hooks: u64,
    /// The DLL was changed or removed after that run: what it says may no longer hold (set here, not by the runtime).
    pub changed: bool,
}

#[derive(Serialize, serde::Deserialize, Clone, Default, Debug, PartialEq)]
#[serde(default)]
pub struct MissingSites {
    #[serde(rename = "mod")]
    pub mod_folder: String,
    pub count: u64,
}

#[derive(Serialize, serde::Deserialize, Clone, Default, Debug, PartialEq)]
#[serde(default)]
pub struct LastRun {
    /// `loaded` (the DLLs were loaded; the game had not reached its first frame) or `started` (every mod's nxmod_init has run).
    pub phase: String,
    pub dll_mods: bool,
    pub dlls: Vec<DllRun>,
    pub missing_sites: Vec<MissingSites>,
    /// When the file was written (seconds since 1970), from its modification time.
    pub at: u64,
    /// ObeliskChamber.exe was built again (Set up) after that run: its notes about hook sites may no longer hold.
    pub rebuilt: bool,
}

fn mtime(p: &Path) -> Option<std::time::SystemTime> {
    fs::metadata(p).and_then(|m| m.modified()).ok()
}

/// The last run's code-mod results, None when the game did not leave any (no code mods, an older runtime, `[fs] mod_status = false`).
/// A DLL changed or removed since is marked `changed`, so the page does not pin an old result on a new file.
pub fn last_run(game_dir: &Path) -> Option<LastRun> {
    let file = game_dir.join(STATUS_FILE);
    let bytes = fs::read(&file).ok()?;
    if bytes.len() > 1 << 20 {
        return None;
    }
    let mut run: LastRun = serde_json::from_slice(&bytes).ok()?;
    let written = mtime(&file)?;
    run.at = written.duration_since(std::time::UNIX_EPOCH).map(|d| d.as_secs()).unwrap_or(0);
    let mods = mods_root(game_dir);
    for d in &mut run.dlls {
        let dll = mods.join(&d.mod_folder).join("exefs").join(&d.dll);
        let bad = d.mod_folder.split('/').any(|c| c.is_empty() || c == "." || c == "..") || d.dll.contains(['/', '\\']);
        let now = fs::metadata(&dll).ok();
        d.changed = bad
            || match &now {
                None => true,
                // the size and write time the game saw: a DLL replaced by hand keeps the archive's date, often an older one
                Some(md) if d.size > 0 || d.mtime > 0 => {
                    let secs = md.modified().ok().and_then(|m| m.duration_since(std::time::UNIX_EPOCH).ok()).map_or(0, |x| x.as_secs());
                    md.len() != d.size || secs.abs_diff(d.mtime) > 2
                }
                Some(md) => md.modified().map_or(true, |m| m > written),
            };
    }
    run.rebuilt = crate::setup::built_at(game_dir, &game_dir.join("ObeliskChamber.exe")).is_some_and(|m| m > written);
    Some(run)
}

/// The installed code mod a crash report's "  in <module>+0x..." line names, from the last run's results: (mod folder, DLL).
pub fn crashed_in(report: &str, run: &LastRun) -> Option<(String, String)> {
    let module = report.lines().find_map(|l| l.strip_prefix("  in "))?.split("+0x").next()?.trim();
    if module.is_empty() {
        return None;
    }
    // a declining DLL stays loaded too (its threads may still run); two mods with a DLL of that name: no guess
    let mut hits = run.dlls.iter().filter(|d| d.state != "load_error" && d.state != "not_code_mod" && d.dll.eq_ignore_ascii_case(module));
    let hit = hits.next()?;
    if hits.next().is_some() {
        return None;
    }
    Some((hit.mod_folder.clone(), hit.dll.clone()))
}

#[derive(Default, serde::Deserialize)]
struct Manifest {
    name: Option<String>,
    version: Option<String>,
    author: Option<String>,
    description: Option<String>,
}

fn leaf_off(folder: &str) -> bool {
    let leaf = folder.rsplit('/').next().unwrap_or(folder);
    leaf.starts_with('-') || leaf.starts_with('_')
}

fn is_hex_id(s: &str) -> bool {
    s.len() == 16 && s.bytes().all(|c| c.is_ascii_hexdigit())
}

/// The launcher's own order prefix: exactly two digits and a hyphen ("07-Name"). Anything else in a name is the author's.
pub fn strip_order_prefix(name: &str) -> &str {
    let b = name.as_bytes();
    if b.len() > 3 && b[0].is_ascii_digit() && b[1].is_ascii_digit() && b[2] == b'-' {
        &name[3..]
    } else {
        name
    }
}

/// A value from the game's ObeliskChamber.ini, read as the runtime reads it (src/diag/config.cpp: sections and keys ignore case, a
/// quoted value verbatim, `;`/`#` comments after whitespace). The environment (NXRT_<SECTION>_<KEY>) wins, as in the game.
pub fn game_setting(game_dir: &Path, section: &str, key: &str) -> Option<String> {
    // an empty variable counts as not set, as in the game
    if let Ok(v) = std::env::var(format!("NXRT_{}_{}", section.to_uppercase(), key.to_uppercase())) {
        if !v.is_empty() {
            return Some(v.trim().to_string());
        }
    }
    let text = fs::read(game_dir.join("ObeliskChamber.ini")).ok()?;
    let text = String::from_utf8_lossy(&text);
    let mut cur = String::new();
    let mut found = None;
    for raw in text.trim_start_matches('\u{feff}').lines() {
        let s = raw.trim();
        if s.is_empty() || s.starts_with(';') || s.starts_with('#') {
            continue;
        }
        if let Some(rest) = s.strip_prefix('[') {
            if let Some(end) = rest.find(']') {
                cur = rest[..end].trim().to_ascii_lowercase();
            }
            continue;
        }
        let Some(eq) = s.find('=') else { continue };
        if cur != section || s[..eq].trim().to_ascii_lowercase() != key {
            continue;
        }
        let rest = &s[eq + 1..];
        let r = rest.trim_start_matches([' ', '\t']);
        let v = if let Some(q) = r.strip_prefix('"') {
            q.find('"').map(|e| q[..e].to_string()).unwrap_or_else(|| q.trim().to_string())
        } else {
            let b = rest.as_bytes();
            let cut = (1..b.len()).find(|&i| (b[i] == b';' || b[i] == b'#') && (b[i - 1] == b' ' || b[i - 1] == b'\t')).unwrap_or(b.len());
            rest[..cut].trim().to_string()
        };
        found = Some(v);
    }
    found
}

/// mod.ini as the runtime reads it (common.cpp read_mod_state): a missing file or line means on.
pub(crate) fn read_state(dir: &Path) -> (bool, bool) {
    let (mut romfs, mut exefs) = (true, true);
    if let Ok(bytes) = fs::read(dir.join("mod.ini")) {
        let text = String::from_utf8_lossy(&bytes); // a comment in another encoding must not hide the switches
        for line in text.trim_start_matches('\u{feff}').lines() {
            let line = line.split(['#', ';']).next().unwrap_or("");
            let Some((k, v)) = line.split_once('=') else { continue };
            let k: String = k.chars().filter(|c| !c.is_whitespace()).collect::<String>().to_ascii_lowercase();
            let v: String = v.chars().filter(|c| !c.is_whitespace()).collect::<String>().to_ascii_lowercase();
            let v = unquote(&v);
            let off = matches!(v, "off" | "0" | "false" | "no");
            match k.as_str() {
                "romfs" => romfs = !off,
                "exefs" => exefs = !off,
                _ => {}
            }
        }
    }
    (romfs, exefs)
}

/// A mod.ini value without one pair of matching quotes around it ("off" or 'off' is off), as Set up reads it (fefw_build.py
/// mod_ini_value) and the game (runtime/src/services/common.cpp read_mod_state). Cases: runtime/tests/data/mod_ini_switches.txt.
fn unquote(v: &str) -> &str {
    let b = v.as_bytes();
    if b.len() >= 2 && b[0] == b[b.len() - 1] && (b[0] == b'"' || b[0] == b'\'') {
        &v[1..v.len() - 1]
    } else {
        v
    }
}

/// The lower-case key of a mod.ini line (the text before `=`, with no comment before it), or None.
fn ini_key(line: &[u8]) -> Option<String> {
    let line = line.split(|&c| c == b'#' || c == b';').next().unwrap_or(&[]);
    let eq = line.iter().position(|&c| c == b'=')?;
    Some(String::from_utf8_lossy(&line[..eq]).trim().to_ascii_lowercase())
}

/// The lines of mod.ini bytes, without a UTF-8 BOM and without line ends.
fn ini_lines(text: &[u8]) -> Vec<&[u8]> {
    let text = text.strip_prefix(b"\xEF\xBB\xBF").unwrap_or(text);
    let mut v: Vec<&[u8]> = text.split(|&c| c == b'\n').map(|l| l.strip_suffix(b"\r").unwrap_or(l)).collect();
    if v.last().is_some_and(|l| l.is_empty()) {
        v.pop();
    }
    v
}

/// mod.ini `text` with its romfs and exefs lines set to these values: the two lines and the "# Written by" line of the game's Mods
/// menu or this page are written first, every other line (such as a mod's own `patch_rules = recomp`, which Set up reads) is kept
/// below them byte for byte (a file in another encoding keeps its other lines too, as the game's menu keeps them).
pub(crate) fn mod_ini_with_parts(text: &[u8], romfs: bool, exefs: bool) -> Vec<u8> {
    let mut out = format!(
        "# Written by the launcher's Mods page. on = this part of the mod is used, off = it is left out.\nromfs = {}\nexefs = {}\n",
        if romfs { "on" } else { "off" },
        if exefs { "on" } else { "off" }
    )
    .into_bytes();
    for line in ini_lines(text) {
        let lead = line.iter().position(|c| !c.is_ascii_whitespace()).unwrap_or(line.len());
        if line[lead..].starts_with(b"# Written by the") || matches!(ini_key(line).as_deref(), Some("romfs" | "exefs")) {
            continue;
        }
        out.extend_from_slice(line);
        out.push(b'\n');
    }
    out
}

/// The mod.ini of a reinstalled mod: the new version's file with the player's romfs / exefs switches from the old one, and the old
/// file's patch_rules line when the new file has none (a player who added it because Set up suggested it keeps it).
pub(crate) fn merged_mod_ini(new: &[u8], old_dir: &Path) -> Vec<u8> {
    let (romfs, exefs) = read_state(old_dir);
    let mut out = mod_ini_with_parts(new, romfs, exefs);
    let has = |t: &[u8]| ini_lines(t).iter().any(|l| ini_key(l).as_deref() == Some("patch_rules"));
    if !has(new) {
        let old = fs::read(old_dir.join("mod.ini")).unwrap_or_default();
        for line in ini_lines(&old).into_iter().filter(|l| ini_key(l).as_deref() == Some("patch_rules")) {
            out.extend_from_slice(line);
            out.push(b'\n');
        }
    }
    out
}

/// Writes mod.ini as the game's Mods menu does (common.cpp mods_set), through a temporary file so a crash leaves the old one. Lines
/// other than romfs and exefs are kept.
fn write_state(dir: &Path, romfs: bool, exefs: bool) -> Result<(), String> {
    let text = mod_ini_with_parts(&fs::read(dir.join("mod.ini")).unwrap_or_default(), romfs, exefs);
    let tmp = dir.join("mod.ini.tmp");
    fs::write(&tmp, text).map_err(|e| format!("Could not write mod.ini: {e}"))?;
    fs::rename(&tmp, dir.join("mod.ini")).map_err(|e| format!("Could not write mod.ini: {e}"))
}

fn lower_ext(p: &Path) -> String {
    p.extension().map(|e| e.to_string_lossy().to_ascii_lowercase()).unwrap_or_default()
}

/// Files and bytes below `dir`, and (when `romfs` is given) the RomFS paths relative to romfs/ with `/`.
fn walk(dir: &Path, rel: &str, out_files: &mut u64, out_bytes: &mut u64, romfs: Option<&mut Vec<String>>) {
    let mut stack = vec![(dir.to_path_buf(), rel.to_string())];
    let mut list = romfs;
    while let Some((d, r)) = stack.pop() {
        let Ok(rd) = fs::read_dir(&d) else { continue };
        for e in rd.flatten() {
            let Ok(ft) = e.file_type() else { continue };
            if ft.is_symlink() {
                continue;
            }
            let name = e.file_name().to_string_lossy().into_owned();
            let child = if r.is_empty() { name.clone() } else { format!("{r}/{name}") };
            if ft.is_dir() {
                stack.push((e.path(), child));
            } else if ft.is_file() {
                *out_files += 1;
                *out_bytes += e.metadata().map(|m| m.len()).unwrap_or(0);
                if let Some(l) = list.as_deref_mut() {
                    l.push(child);
                }
            }
        }
    }
}

fn exefs_counts(dir: &Path) -> (u32, u32, u32) {
    let (mut patches, mut dlls, mut sites) = (0, 0, 0);
    let mut stack = vec![dir.to_path_buf()];
    while let Some(d) = stack.pop() {
        let Ok(rd) = fs::read_dir(&d) else { continue };
        for e in rd.flatten() {
            let p = e.path();
            let Ok(ft) = e.file_type() else { continue };
            if ft.is_dir() {
                if !e.file_name().to_string_lossy().starts_with('.') {
                    stack.push(p);
                }
                continue;
            }
            match lower_ext(&p).as_str() {
                "ips" | "ips32" | "pchtxt" => patches += 1,
                "dll" => dlls += 1,
                "sites" => sites += 1,
                _ => {}
            }
        }
    }
    (patches, dlls, sites)
}

fn thumb_of(dir: &Path) -> Option<String> {
    for (ext, mime) in [("png", "image/png"), ("jpg", "image/jpeg"), ("jpeg", "image/jpeg"), ("webp", "image/webp")] {
        let p = dir.join(format!("thumb.{ext}"));
        let Ok(m) = fs::metadata(&p) else { continue };
        if !m.is_file() || m.len() > 2 * 1024 * 1024 {
            continue;
        }
        let bytes = fs::read(&p).ok()?;
        return Some(format!("data:{mime};base64,{}", base64(&bytes)));
    }
    None
}

fn base64(b: &[u8]) -> String {
    const T: &[u8; 64] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    let mut s = String::with_capacity((b.len() + 2) / 3 * 4);
    for c in b.chunks(3) {
        let n = (c[0] as u32) << 16 | (*c.get(1).unwrap_or(&0) as u32) << 8 | *c.get(2).unwrap_or(&0) as u32;
        for i in 0..4 {
            if i <= c.len() {
                s.push(T[(n >> (18 - 6 * i) & 63) as usize] as char);
            } else {
                s.push('=');
            }
        }
    }
    s
}

struct Found {
    folder: String,
    dir: PathBuf,
    off_by_name: bool,
}

/// The mods below `root`, switched-off ones too, as common.cpp find_mods walks them.
fn discover(root: &Path) -> Vec<Found> {
    // [fs] romfs_ext = false: romfslite/ and romfs_ext/ do not make a mod, as in the game (common.cpp find_mods)
    let ext_on = root
        .parent()
        .and_then(|g| game_setting(g, "fs", "romfs_ext"))
        .map(|s| !matches!(s.to_ascii_lowercase().as_str(), "0" | "false" | "off" | "no"))
        .unwrap_or(true);
    let parts: &[&str] = if ext_on { &["romfs", "romfslite", "romfs_ext", "exefs"] } else { &["romfs", "exefs"] };
    let mut out = Vec::new();
    fn rec(dir: &Path, name: &str, depth: usize, off: bool, parts: &[&str], out: &mut Vec<Found>) {
        if depth > 0 && parts.iter().any(|p| dir.join(p).is_dir()) {
            out.push(Found { folder: name.to_string(), dir: dir.to_path_buf(), off_by_name: off });
            return;
        }
        if depth >= MAX_DEPTH {
            return;
        }
        let Ok(rd) = fs::read_dir(dir) else { return };
        // followed through links and junctions, as the runtime's is_directory does
        let mut subs: Vec<_> = rd.flatten().filter(|e| fs::metadata(e.path()).map(|m| m.is_dir()).unwrap_or(false)).collect();
        subs.sort_by_key(|e| e.file_name());
        for e in subs {
            let sub = e.file_name().to_string_lossy().into_owned();
            if sub.is_empty() || sub.starts_with('.') {
                continue;
            }
            // the game's own title folder, and a DLC's (its mods change that DLC's files, so they are listed too)
            if is_hex_id(&sub) && !u64::from_str_radix(&sub, 16).is_ok_and(|id| id == crate::setup::PROGRAM_ID || crate::setup::is_dlc_id(id)) {
                continue;
            }
            let child = if name.is_empty() { sub.clone() } else { format!("{name}/{sub}") };
            rec(&e.path(), &child, depth + 1, off || sub.starts_with('-') || sub.starts_with('_'), parts, out);
        }
    }
    rec(root, "", 0, false, parts, &mut out);
    out
}

/// The mods with an exefs/ folder as Set up counts them for hook sites (fefw_build.py find_mod_dirs with include_off): (folder below
/// mods/, path), switched-off ones too, a DLC's mods not (their exefs/ is not used).
pub(crate) fn code_mod_dirs(root: &Path) -> Vec<(String, PathBuf)> {
    discover(root).into_iter().filter(|f| f.dir.join("exefs").is_dir() && !for_a_dlc(&f.folder)).map(|f| (f.folder, f.dir)).collect()
}

/// Whether the mod changes a DLC's files (it is in that DLC's title folder).
fn for_a_dlc(folder: &str) -> bool {
    folder.split('/').any(|s| is_hex_id(s) && u64::from_str_radix(s, 16).is_ok_and(crate::setup::is_dlc_id))
}

/// The reasons Set up left mods' code patches out, from its record of the last run (<game>/exefs/exefs_mods.txt, fefw_build.py
/// write_exefs_record): mod folder -> why.
fn patches_left_out(game_dir: &Path) -> HashMap<String, String> {
    let text = fs::read(game_dir.join("exefs").join("exefs_mods.txt")).unwrap_or_default();
    String::from_utf8_lossy(&text)
        .lines()
        .filter_map(|l| {
            let mut t = l.splitn(3, '\t');
            (t.next()? == "left out").then_some(())?;
            Some((t.next()?.to_string(), t.next().unwrap_or("").trim().to_string()))
        })
        .collect()
}

/// A folder left as `.oc-reorder-N-<name>` by a reorder that stopped half way gets its name back (or `<name> (2)` if taken).
fn recover_reorder(root: &Path) -> u32 {
    let mut n = 0;
    let Ok(rd) = fs::read_dir(root) else { return 0 };
    for e in rd.flatten() {
        let name = e.file_name().to_string_lossy().into_owned();
        let Some(rest) = name.strip_prefix(REORDER_TMP) else { continue };
        let Some((_, orig)) = rest.split_once('-') else { continue };
        let mut target = root.join(orig);
        let mut k = 2;
        while target.exists() {
            target = root.join(format!("{orig} ({k})"));
            k += 1;
        }
        if fs::rename(e.path(), &target).is_ok() {
            n += 1;
        }
    }
    n
}

/// The mods folder of the update the run folder is set up for: mods for the newest update, mods-131072 for 131072 (layout.rs; the
/// ini's [fs] mods names the same folder after Set up, settings.rs).
pub fn mods_root(game_dir: &Path) -> PathBuf {
    crate::layout::with_suffix(&game_dir.join("mods"), crate::saves::version_suffix(game_dir))
}

/// What the Mods page shows.
pub fn list(game_dir: &Path) -> Snapshot {
    let root = mods_root(game_dir);
    let _g = write_lock();
    let recovered = recover_reorder(&root) + crate::mod_install::recover_old(&root);
    // compared exactly, as fs.cpp does (anything but "last" is first)
    let priority = match game_setting(game_dir, "fs", "mod_priority") {
        Some(ref s) if s == "last" => "last",
        _ => "first",
    };
    let exact_case = game_setting(game_dir, "fs", "mod_name_case").map(|s| s.eq_ignore_ascii_case("exact")).unwrap_or(false);
    let exefs_order = if game_setting(game_dir, "mods", "exefs_order").is_some_and(|s| s.eq_ignore_ascii_case("case_sensitive") || s.eq_ignore_ascii_case("eden")) { "case_sensitive" } else { "ignore_case" };
    let dll_mods = game_setting(game_dir, "fs", "dll_mods").map(|s| !matches!(s.to_ascii_lowercase().as_str(), "0" | "false" | "off" | "no")).unwrap_or(true);
    let left_out = patches_left_out(game_dir);
    let hooks_left: HashMap<String, String> = crate::setup::hooks_left_out(game_dir, &root).into_iter().collect();
    let mut mods = Vec::new();
    let mut romfs_of: Vec<Vec<String>> = Vec::new();
    for f in discover(&root) {
        let manifest: Manifest = fs::read(f.dir.join("mod.json")).ok().and_then(|b| serde_json::from_slice(&b).ok()).unwrap_or_default();
        let (romfs_on, exefs_on) = read_state(&f.dir);
        // a DLC's mods change that DLC's files, not the game's: they never clash with the game's mods here
        let for_dlc = for_a_dlc(&f.folder);
        // romfslite/ and romfs_ext/ are data parts too (common.cpp find_mods), switched with romfs in mod.ini
        let has_romfs = ["romfs", "romfslite", "romfs_ext"].iter().any(|p| f.dir.join(p).is_dir());
        let has_exefs = f.dir.join("exefs").is_dir();
        // a DLC's mod: its exefs/ is not used (only the DLC's files are changed), so nothing of it is counted as code
        let (patches, dlls, sites) = if has_exefs && !for_dlc { exefs_counts(&f.dir.join("exefs")) } else { (0, 0, 0) };
        let (mut files, mut bytes) = (0u64, 0u64);
        let mut paths = Vec::new();
        if has_romfs {
            walk(&f.dir.join("romfs"), "", &mut files, &mut bytes, Some(&mut paths));
            walk(&f.dir.join("romfslite"), "", &mut files, &mut bytes, Some(&mut paths));
            walk(&f.dir.join("romfs_ext"), "", &mut files, &mut bytes, None);
            paths.sort();
            paths.dedup(); // a path in both romfs/ and romfslite/ is one file of this mod
        }
        let romfs_files = files;
        if has_exefs {
            walk(&f.dir.join("exefs"), "", &mut files, &mut bytes, None);
        }
        let source: serde_json::Value = fs::read(f.dir.join("source.json")).ok().and_then(|b| serde_json::from_slice(&b).ok()).unwrap_or_default();
        let leaf = f.folder.rsplit('/').next().unwrap_or(&f.folder);
        let leaf = leaf.trim_start_matches(['-', '_']);
        let name = manifest.name.filter(|s| !s.trim().is_empty()).unwrap_or_else(|| strip_order_prefix(leaf).to_string());
        mods.push(ModEntry {
            top_level: !f.folder.contains('/'),
            name,
            version: manifest.version.filter(|s| !s.trim().is_empty()),
            author: manifest.author.filter(|s| !s.trim().is_empty()),
            description: manifest.description.filter(|s| !s.trim().is_empty()),
            thumb: thumb_of(&f.dir),
            off_by_parent: f.off_by_name && !leaf_off(&f.folder),
            off_by_name: f.off_by_name,
            has_romfs,
            has_exefs,
            romfs_on,
            exefs_on,
            patches,
            dlls,
            sites,
            left_out: if has_exefs { left_out.get(&f.folder).cloned() } else { None },
            hooks_left_out: hooks_left.get(&f.folder).cloned(),
            romfs_files,
            bytes,
            gamebanana_id: source.get("gamebanana_id").and_then(|v| v.as_str()).map(String::from),
            page_url: source.get("page_url").and_then(|v| v.as_str()).filter(|u| u.starts_with("https://")).map(String::from),
            source_updated: source.get("updated_at").and_then(|v| v.as_u64()),
            source_file_id: source.get("file_id").and_then(|v| v.as_str()).map(String::from),
            folder: f.folder,
        });
        romfs_of.push(if has_romfs && romfs_on && !f.off_by_name && !for_dlc { paths } else { Vec::new() });
    }
    // The game's order: by name bytes (first wins) or ignoring case (last wins), src/services/fs.cpp.
    let mut order: Vec<usize> = (0..mods.len()).collect();
    // Sorted by the name inside the title folder (contents/<id>/X and <id>/X sort as X, as Eden's load/<id>/X), then the whole path.
    if priority == "first" {
        order.sort_by(|&a, &b| {
            let (fa, fb) = (&mods[a].folder, &mods[b].folder);
            (name_in_title(fa).as_bytes(), fa.as_bytes()).cmp(&(name_in_title(fb).as_bytes(), fb.as_bytes()))
        });
    } else {
        order.sort_by(|&a, &b| {
            let (fa, fb) = (mods[a].folder.to_ascii_lowercase(), mods[b].folder.to_ascii_lowercase());
            (name_in_title(&fb), fb.as_str()).cmp(&(name_in_title(&fa), fa.as_str()))
        });
    }
    // first owner of each path in that order wins
    let mut owner: HashMap<String, (usize, String)> = HashMap::new();
    let mut pairs: BTreeMap<(usize, usize), (u32, Vec<String>)> = BTreeMap::new();
    for &i in &order {
        for p in &romfs_of[i] {
            let key = if exact_case { p.clone() } else { p.to_ascii_lowercase() };
            match owner.get(&key) {
                Some((w, _)) if *w == i => {} // the same file in this mod's romfs/ and romfslite/
                Some((w, shown)) => {
                    let e = pairs.entry((*w, i)).or_default();
                    e.0 += 1;
                    if e.1.len() < 20 {
                        e.1.push(shown.clone());
                    }
                }
                None => {
                    owner.insert(key, (i, p.clone()));
                }
            }
        }
    }
    let clashes = pairs
        .into_iter()
        .map(|((w, l), (files, examples))| Clash { winner: mods[w].folder.clone(), loser: mods[l].folder.clone(), files, examples })
        .collect();
    // shown in the game's order: the mod that wins clashes first
    let mods = order.iter().map(|&i| mods[i].clone()).collect();
    Snapshot { mods_dir: root.to_string_lossy().into_owned(), mods, clashes, priority: priority.to_string(), exact_case, dll_mods, exefs_order: exefs_order.to_string(), recovered, last_run: last_run(game_dir) }
}

/// `folder` as a path inside mods/, refusing anything that could leave it.
fn resolve(game_dir: &Path, folder: &str) -> Result<PathBuf, String> {
    let root = mods_root(game_dir);
    let rel = Path::new(folder);
    if folder.is_empty() || rel.is_absolute() || !rel.components().all(|c| matches!(c, Component::Normal(_))) {
        return Err("That is not a mod folder.".into());
    }
    let p = root.join(rel);
    let (Ok(cr), Ok(cp)) = (root.canonicalize(), p.canonicalize()) else { return Err("That mod is not there any more.".into()) };
    if !cp.starts_with(&cr) || cp == cr {
        return Err("That is not a mod folder.".into());
    }
    if !["romfs", "romfslite", "romfs_ext", "exefs"].iter().any(|k| p.join(k).is_dir()) {
        return Err("That folder is not a mod (no romfs or exefs folder in it).".into());
    }
    Ok(p)
}

/// Switches a mod's parts in its mod.ini. A mod off by its name (`_name`) is given its name back when a part is switched on.
pub fn set_parts(game_dir: &Path, folder: &str, romfs: bool, exefs: bool) -> Result<String, String> {
    let _g = write_lock();
    let mut dir = resolve(game_dir, folder)?;
    if let Some((parent, _)) = folder.rsplit_once('/') {
        if parent.split('/').any(|p| p.starts_with('-') || p.starts_with('_')) {
            return Err(format!("This mod is off because its folder {parent} starts with - or _: rename that folder to switch it on."));
        }
    }
    let mut folder = folder.to_string();
    let leaf = dir.file_name().map(|n| n.to_string_lossy().into_owned()).unwrap_or_default();
    if (romfs || exefs) && (leaf.starts_with('_') || leaf.starts_with('-')) {
        let plain = leaf.trim_start_matches(['-', '_']);
        if plain.is_empty() {
            return Err("This mod's folder name is only - or _: rename it first.".into());
        }
        let target = dir.with_file_name(plain);
        if target.exists() {
            return Err(format!("There is already a folder named {plain}: rename one of them first."));
        }
        fs::rename(&dir, &target).map_err(|e| format!("Could not rename the mod's folder: {e}"))?;
        folder = match folder.rsplit_once('/') {
            Some((parent, _)) => format!("{parent}/{plain}"),
            None => plain.to_string(),
        };
        dir = target;
    }
    write_state(&dir, romfs, exefs)?;
    Ok(folder)
}

/// Makes the top-level mods win in the order given (first = wins clashes): each is renamed `NN-name`, numbered for the game's
/// [fs] mod_priority (with `first`, 01 wins; with `last`, the highest number). Two passes through temporary names, so a swap of two
/// names never collides; a pass that stops half way is undone at the next list(). Returns old folder -> new folder.
pub fn reorder(game_dir: &Path, wins_first: &[String]) -> Result<BTreeMap<String, String>, String> {
    let _g = write_lock();
    let root = mods_root(game_dir);
    let priority_last = game_setting(game_dir, "fs", "mod_priority").map(|s| s == "last").unwrap_or(false);
    let mut seen = std::collections::HashSet::new();
    for f in wins_first {
        if f.contains('/') || !seen.insert(f.clone()) {
            return Err("Only top-level mods can be reordered, each once.".into());
        }
        resolve(game_dir, f)?;
    }
    let n = wins_first.len();
    let width = 2usize;
    if n > 99 {
        return Err("More than 99 mods: reorder them by renaming their folders.".into());
    }
    let mut plan = Vec::new();
    for (i, f) in wins_first.iter().enumerate() {
        let off = f.starts_with('_') || f.starts_with('-');
        let stem = strip_order_prefix(f.trim_start_matches(['-', '_'])).to_string();
        let rank = if priority_last { n - i } else { i + 1 };
        let new = format!("{}{:0width$}-{stem}", if off { &f[..1] } else { "" }, rank);
        plan.push((f.clone(), new));
    }
    let mut map = BTreeMap::new();
    let changed: Vec<_> = plan.into_iter().filter(|(a, b)| a != b).collect();
    for (a, b) in &changed {
        if root.join(b).exists() && !changed.iter().any(|(x, _)| x == b) {
            return Err(format!("There is already a folder named {b}: rename it first."));
        }
        map.insert(a.clone(), b.clone());
    }
    let mut temps = Vec::new();
    for (k, (a, _)) in changed.iter().enumerate() {
        let tmp = root.join(format!("{REORDER_TMP}{k}-{a}"));
        if let Err(e) = fs::rename(root.join(a), &tmp) {
            for (orig, t) in temps.iter().rev() {
                let _ = fs::rename(t, root.join(orig));
            }
            return Err(format!("Could not rename {a}: {e}"));
        }
        temps.push((a.clone(), tmp));
    }
    for ((_, b), (_, tmp)) in changed.iter().zip(temps.iter()) {
        fs::rename(tmp, root.join(b)).map_err(|e| format!("Could not rename to {b}: {e}"))?;
    }
    Ok(map)
}

/// Deletes a mod's folder (asked first on the page).
pub fn delete(game_dir: &Path, folder: &str) -> Result<(), String> {
    let _g = write_lock();
    let dir = resolve(game_dir, folder)?;
    fs::remove_dir_all(&dir).map_err(|e| format!("Could not delete the mod: {e}"))
}

pub fn dir_of(game_dir: &Path, folder: &str) -> Result<PathBuf, String> {
    resolve(game_dir, folder)
}

/// The name a mod has inside its title folder, as the game's mod_name_in_title (src/services/fs.cpp): "contents/<id>/X" and
/// "<id>/X" give "X", other names stay.
fn name_in_title(name: &str) -> &str {
    let mut from = 0;
    let mut at = 0;
    for seg in name.split('/') {
        let end = at + seg.len();
        if seg.len() == 16 && seg.bytes().all(|c| c.is_ascii_hexdigit()) {
            from = end + 1;
        }
        at = end + 1;
    }
    if from >= name.len() { name } else { &name[from..] }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn mk(root: &Path, rel: &str, files: &[&str]) {
        for f in files {
            let p = root.join("mods").join(rel).join(f);
            fs::create_dir_all(p.parent().unwrap()).unwrap();
            fs::write(p, b"x").unwrap();
        }
    }

    fn tmp() -> PathBuf {
        let d = std::env::temp_dir().join(format!("oc-mods-test-{}-{:?}", std::process::id(), std::thread::current().id()));
        let _ = fs::remove_dir_all(&d);
        fs::create_dir_all(&d).unwrap();
        d
    }

    /// The cases the game (common.cpp read_mod_state) and Set up (fefw_build.py mod_exefs_on) are tested against too.
    #[test]
    fn mod_ini_switches_shared_cases() {
        let cases = include_str!("../../../runtime/tests/data/mod_ini_switches.txt");
        let g = tmp();
        let mut n = 0;
        for case in cases.lines().filter(|l| !l.starts_with('#') && !l.trim().is_empty()) {
            let mut it = case.splitn(3, '\t');
            let (romfs, exefs, line) = (it.next().unwrap() == "on", it.next().unwrap() == "on", it.next().unwrap());
            fs::write(g.join("mod.ini"), format!("{line}\n")).unwrap();
            assert_eq!(read_state(&g), (romfs, exefs), "mod.ini line {line:?}");
            n += 1;
        }
        assert!(n >= 10);
    }

    #[test]
    fn romfslite_and_romfs_ext_make_a_mod_and_one_mods_two_layers_do_not_clash() {
        let g = tmp();
        mk(&g, "Ext", &["romfs_ext/Data/a.bin.stub", "romfs_ext/Data/b.bin.ips"]);
        mk(&g, "Lite", &["romfs/Data/a.bin", "romfslite/Data/A.bin", "romfslite/Data/c.bin"]);
        let s = list(&g);
        let names: Vec<&str> = s.mods.iter().map(|m| m.folder.as_str()).collect();
        assert_eq!(names, vec!["Ext", "Lite"]);
        assert!(s.mods.iter().all(|m| m.has_romfs));
        assert!(s.clashes.is_empty());
        assert!(dir_of(&g, "Ext").is_ok());
    }

    #[test]
    fn a_dlcs_mods_are_listed_and_never_clash_with_the_games() {
        let g = tmp();
        mk(&g, "04007EF01F8AF001/Dlc", &["romfs/Data/a.bin"]);
        mk(&g, "0100000000000000/Other", &["romfs/Data/a.bin"]);
        mk(&g, "Game", &["romfs/Data/a.bin"]);
        let s = list(&g);
        let names: Vec<&str> = s.mods.iter().map(|m| m.folder.as_str()).collect();
        assert_eq!(names, vec!["04007EF01F8AF001/Dlc", "Game"]);
        assert!(s.clashes.is_empty());
        assert!(crate::setup::is_dlc_id(0x04007EF01F8AF001) && !crate::setup::is_dlc_id(0x04007EF01F8AF000));
    }

    #[test]
    fn writing_the_parts_keeps_a_mods_own_lines() {
        let g = tmp();
        fs::write(g.join("mod.ini"), "\u{feff}exefs = off\r\npatch_rules = recomp ; made for EmblemWeave\r\nROMFS = off\n# Written by the game's mod menu.\n").unwrap();
        assert_eq!(read_state(&g), (false, false));
        write_state(&g, true, false).unwrap();
        let text = fs::read_to_string(g.join("mod.ini")).unwrap();
        assert!(text.contains("romfs = on\nexefs = off\n"), "{text}");
        assert!(text.contains("patch_rules = recomp ; made for EmblemWeave"), "{text}");
        assert_eq!(text.matches("# Written by").count(), 1, "{text}");
        assert!(!text.contains("ROMFS"), "{text}");
        assert_eq!(read_state(&g), (true, false));
    }

    #[test]
    fn writing_the_parts_keeps_lines_in_another_encoding() {
        let g = tmp();
        fs::write(g.join("mod.ini"), b"; \x83\x82\x83h\nromfs = off\npatch_rules = recomp\n").unwrap();   // Shift-JIS comment
        write_state(&g, false, true).unwrap();
        let bytes = fs::read(g.join("mod.ini")).unwrap();
        assert!(bytes.windows(6).any(|w| w == b"; \x83\x82\x83h"));
        assert!(bytes.windows(20).any(|w| w == b"patch_rules = recomp"));
        assert_eq!(read_state(&g), (false, true));
    }

    #[test]
    fn name_in_title_drops_the_title_folders() {
        assert_eq!(name_in_title("contents/0100A6301214E000/Alpha"), "Alpha");
        assert_eq!(name_in_title("0100A6301214E000/Alpha"), "Alpha");
        assert_eq!(name_in_title("Zebra"), "Zebra");
        assert_eq!(name_in_title("My Pack/x"), "My Pack/x");
        assert_eq!(name_in_title("0100A6301214E000"), "0100A6301214E000");
    }

    #[test]
    fn order_prefix_is_only_two_digits_and_a_hyphen() {
        assert_eq!(strip_order_prefix("07-Name"), "Name");
        assert_eq!(strip_order_prefix("2-in-1 Pack"), "2-in-1 Pack");
        assert_eq!(strip_order_prefix("2_player"), "2_player");
        assert_eq!(strip_order_prefix("100-x"), "100-x");
    }

    #[test]
    fn first_wins_by_name_bytes_and_mod_ini_parts() {
        let g = tmp();
        mk(&g, "B", &["romfs/Data/a.bin", "romfs/Data/b.bin"]);
        mk(&g, "a", &["romfs/data/A.bin", "exefs/x.pchtxt"]);
        mk(&g, "_off", &["romfs/Data/a.bin"]);
        let s = list(&g);
        assert_eq!(s.priority, "first");
        // "B" sorts before "a" by bytes: it wins and is listed first
        assert_eq!(s.mods.iter().map(|m| m.folder.as_str()).collect::<Vec<_>>(), vec!["B", "_off", "a"]);
        assert_eq!(s.clashes.len(), 1);
        assert_eq!((s.clashes[0].winner.as_str(), s.clashes[0].loser.as_str(), s.clashes[0].files), ("B", "a", 1));
        let a = s.mods.iter().find(|m| m.folder == "a").unwrap();
        assert_eq!((a.patches, a.romfs_files), (1, 1));
        // switching a's RomFS off in mod.ini ends the clash
        set_parts(&g, "a", false, true).unwrap();
        assert!(list(&g).clashes.is_empty());
        assert!(fs::read_to_string(g.join("mods/a/mod.ini")).unwrap().contains("romfs = off"));
        // switching on a mod that is off by name gives it its name back
        assert_eq!(set_parts(&g, "_off", true, true).unwrap(), "off");
        assert!(g.join("mods/off/romfs").is_dir());
        let _ = fs::remove_dir_all(&g);
    }

    #[test]
    fn last_priority_ignores_case() {
        let g = tmp();
        fs::write(g.join("ObeliskChamber.ini"), "[FS]\nmod_priority = last ; as before 0.3.3\n").unwrap();
        mk(&g, "B", &["romfs/x.bin"]);
        mk(&g, "a", &["romfs/X.bin"]);
        let s = list(&g);
        assert_eq!(s.priority, "last");
        assert_eq!((s.clashes[0].winner.as_str(), s.clashes[0].loser.as_str()), ("B", "a"));
        let _ = fs::remove_dir_all(&g);
    }

    #[test]
    fn exact_case_has_no_clash_between_cases() {
        let g = tmp();
        fs::write(g.join("ObeliskChamber.ini"), "[fs]\nmod_name_case = exact\n").unwrap();
        mk(&g, "A", &["romfs/x.bin"]);
        mk(&g, "B", &["romfs/X.bin"]);
        assert!(list(&g).clashes.is_empty());
        let _ = fs::remove_dir_all(&g);
    }

    #[test]
    fn reorder_numbers_so_the_first_wins_and_keeps_names() {
        let g = tmp();
        mk(&g, "Zed", &["romfs/x.bin"]);
        mk(&g, "01-Alpha", &["romfs/x.bin"]);
        mk(&g, "2-in-1 Pack", &["romfs/x.bin"]);
        let map = reorder(&g, &["Zed".into(), "2-in-1 Pack".into(), "01-Alpha".into()]).unwrap();
        assert_eq!(map.get("Zed").map(String::as_str), Some("01-Zed"));
        assert_eq!(map.get("2-in-1 Pack").map(String::as_str), Some("02-2-in-1 Pack"));
        assert_eq!(map.get("01-Alpha").map(String::as_str), Some("03-Alpha"));
        let s = list(&g);
        assert_eq!(s.mods[0].folder, "01-Zed");
        assert!(s.clashes.iter().all(|c| c.winner == "01-Zed"));
        let _ = fs::remove_dir_all(&g);
    }

    #[test]
    fn left_out_reasons_come_from_set_ups_record_and_the_hook_rule() {
        let g = std::env::temp_dir().join(format!("oc-mods-test-left-{}", std::process::id()));
        let _ = fs::remove_dir_all(&g);
        for m in ["Pack/A", "B", "C"] {
            fs::create_dir_all(g.join("mods").join(m).join("exefs")).unwrap();
        }
        fs::write(g.join("mods/Pack/A/exefs/a.ips"), b"x").unwrap();
        fs::write(g.join("mods/B/exefs/b.ips"), b"x").unwrap();
        fs::write(g.join("mods/C/exefs/c.sites"), b"inline 0x7100000000\n").unwrap();
        assert!(list(&g).mods.iter().all(|m| m.left_out.is_none() && m.hooks_left_out.is_none()), "nothing before the first Set up");
        fs::create_dir_all(g.join("exefs")).unwrap();
        fs::write(g.join("exefs/exefs_mods.txt"), "# written by Set up\napplied\tB\tleft out\nleft out\tPack/A\ta.ips is cut short\nleft out\tGone\tx\n").unwrap();
        fs::write(g.join("exefs/main"), [0u8; 0x60]).unwrap();
        let s = list(&g);
        let of = |f: &str| s.mods.iter().find(|m| m.folder == f).unwrap();
        assert_eq!(of("Pack/A").left_out.as_deref(), Some("a.ips is cut short"));
        assert!(of("B").left_out.is_none() && of("B").hooks_left_out.is_none());
        assert!(of("C").hooks_left_out.as_deref().unwrap().contains("has no @nsobid line"));
        let _ = fs::remove_dir_all(&g);
    }

    #[test]
    fn a_stopped_reorder_is_undone() {
        let g = tmp();
        mk(&g, ".oc-reorder-0-Mine", &["romfs/x.bin"]);
        let s = list(&g);
        assert_eq!(s.recovered, 1);
        assert_eq!(s.mods[0].folder, "Mine");
        let _ = fs::remove_dir_all(&g);
    }

    #[test]
    fn paths_outside_mods_are_refused() {
        let g = tmp();
        mk(&g, "A", &["romfs/x.bin"]);
        assert!(resolve(&g, "../A").is_err());
        assert!(resolve(&g, "").is_err());
        assert!(resolve(&g, "A/romfs").is_err());
        assert!(resolve(&g, "A").is_ok());
        let _ = fs::remove_dir_all(&g);
    }

    #[test]
    fn last_run_reads_the_runtime_file_and_marks_changed_dlls() {
        let g = tmp();
        mk(&g, "01-Cam/exefs", &["cam.dll"]);
        mk(&g, "pack/Helper/exefs", &["helper.dll"]);
        assert_eq!(last_run(&g), None);
        // as runtime/src/services/mods_dll.cpp write_status writes it
        let text = r#"{
  "version": 1,
  "phase": "started",
  "dll_mods": true,
  "dlls": [
    {"mod": "01-Cam", "dll": "cam.dll", "state": "started", "error": 0, "code": 0, "hooks": 3, "bad_hooks": 1},
    {"mod": "pack/Helper", "dll": "helper.dll", "state": "load_error", "error": 126, "code": 0, "hooks": 0, "bad_hooks": 0},
    {"mod": "Gone", "dll": "gone.dll", "state": "started", "error": 0, "code": 0, "hooks": 1, "bad_hooks": 0},
    {"mod": "../x", "dll": "a.dll", "state": "started", "error": 0, "code": 0, "hooks": 1, "bad_hooks": 0}
  ],
  "missing_sites": [{"mod": "01-Cam", "count": 2}]
}
"#;
        std::thread::sleep(std::time::Duration::from_millis(20));
        fs::write(g.join(STATUS_FILE), text).unwrap();
        let r = last_run(&g).unwrap();
        assert_eq!(r.phase, "started");
        assert!(r.dll_mods && r.at > 0);
        assert_eq!(r.dlls.len(), 4);
        assert_eq!((r.dlls[0].hooks, r.dlls[0].bad_hooks, r.dlls[0].changed), (3, 1, false));
        assert_eq!((r.dlls[1].state.as_str(), r.dlls[1].error, r.dlls[1].changed), ("load_error", 126, false));
        assert!(r.dlls[2].changed, "a DLL that is gone");
        assert!(r.dlls[3].changed, "a folder outside mods/");
        assert_eq!(r.missing_sites, vec![MissingSites { mod_folder: "01-Cam".into(), count: 2 }]);
        // a DLL replaced after the run
        std::thread::sleep(std::time::Duration::from_millis(1100));
        mk(&g, "01-Cam/exefs", &["cam.dll"]);
        assert!(last_run(&g).unwrap().dlls[0].changed);
        // the listing carries it
        assert!(list(&g).last_run.is_some());
        // a file that is not the runtime's
        fs::write(g.join(STATUS_FILE), "not json").unwrap();
        assert_eq!(last_run(&g), None);
        let _ = fs::remove_dir_all(&g);
    }

    #[test]
    fn a_crash_report_names_the_code_mod_it_stopped_in() {
        let run = LastRun {
            phase: "started".into(),
            dll_mods: true,
            dlls: vec![
                DllRun { mod_folder: "01-Cam".into(), dll: "PhotoStudio.dll".into(), state: "started".into(), ..Default::default() },
                DllRun { mod_folder: "Off".into(), dll: "off.dll".into(), state: "load_error".into(), ..Default::default() },
            ],
            ..Default::default()
        };
        let report = "HOST EXCEPTION 0xC0000005 at host address 0x7ff8 on thread main (tid 1)\n  in photostudio.dll+0x1a2b (draw+0x10)\n";
        assert_eq!(crashed_in(report, &run), Some(("01-Cam".into(), "PhotoStudio.dll".into())));
        assert_eq!(crashed_in("HOST EXCEPTION 0xC0000005\n  in fefw_rt.dll+0x10\n", &run), None);
        assert_eq!(crashed_in("HOST EXCEPTION 0xC0000005\n  in off.dll+0x10\n", &run), None, "a DLL that never loaded");
        assert_eq!(crashed_in("HOST EXCEPTION 0xC0000005\n  in 0x7ff8\n", &run), None);
        let mut two = run.clone();
        two.dlls.push(DllRun { mod_folder: "Other".into(), dll: "photostudio.dll".into(), state: "declined_init".into(), ..Default::default() });
        assert_eq!(crashed_in(report, &two), None, "two mods with that DLL name");
    }

    #[test]
    fn a_dll_replaced_with_an_older_date_or_a_rebuilt_exe_is_seen() {
        let g = tmp();
        mk(&g, "Cam/exefs", &["cam.dll"]); // 1 byte
        let dll = g.join("mods/Cam/exefs/cam.dll");
        let secs = mtime(&dll).unwrap().duration_since(std::time::UNIX_EPOCH).unwrap().as_secs();
        let status = |size: u64| {
            format!(r#"{{"phase": "started", "dll_mods": true, "dlls": [{{"mod": "Cam", "dll": "cam.dll", "size": {size}, "mtime": {secs}, "state": "started", "hooks": 1}}], "missing_sites": [{{"mod": "Cam", "count": 1}}]}}"#)
        };
        std::thread::sleep(std::time::Duration::from_millis(20));
        fs::write(g.join(STATUS_FILE), status(1)).unwrap();
        let r = last_run(&g).unwrap();
        assert!(!r.dlls[0].changed && !r.rebuilt);
        // the same date, another size (a file unpacked with the archive's date)
        fs::write(g.join(STATUS_FILE), status(7)).unwrap();
        assert!(last_run(&g).unwrap().dlls[0].changed);
        // Set up built the game again after that run
        fs::write(g.join(STATUS_FILE), status(1)).unwrap();
        std::thread::sleep(std::time::Duration::from_millis(1100));
        fs::write(g.join("ObeliskChamber.exe"), b"MZ").unwrap();
        assert!(last_run(&g).unwrap().rebuilt);
        // and once more without a new exe (a mod swap)
        std::thread::sleep(std::time::Duration::from_millis(20));
        fs::write(g.join(STATUS_FILE), status(1)).unwrap();
        assert!(!last_run(&g).unwrap().rebuilt);
        std::thread::sleep(std::time::Duration::from_millis(20));
        fs::create_dir_all(g.join("build")).unwrap();
        fs::write(g.join("build/done.json"), b"{}").unwrap();
        assert!(last_run(&g).unwrap().rebuilt);
        let _ = fs::remove_dir_all(&g);
    }
}
