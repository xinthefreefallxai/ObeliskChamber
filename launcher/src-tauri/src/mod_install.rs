//! Installing a mod from an archive (.zip, .7z) or a folder into mods/, for the Mods page.
//!
//! Ported in idea and flow from metrist38/fefw-recomp #273 and #287 (launcher mod installer, GPL-3, as this project): the source is
//! looked into first (inspect: unpacked to a staging folder inside mods/, the mods in it listed), then the mods the player picked are
//! copied in, each flat as mods/<name>/ (install). Differences from theirs:
//! - the unpacked size is capped while copying, for zip as for 7z (their zip cap trusted the sizes the entries claimed);
//! - entry names with `:` (NTFS streams), Windows device names and over-long names are refused;
//! - a replaced mod keeps its mod.ini (the parts the player switched off), and nothing is renamed to fit an order: the Mods page's
//!   own reorder does that when the player asks for the new mod to win;
//! - no .rar (an outside tool would run on the archive) and no remote catalogue here;
//! - like theirs, everything a mod holds next to romfs/ and exefs/ is copied with it (a mod's own data folders, its manifest, README,
//!   LICENSE and source), within a budget per mod (EXTRA_MAX_*). Links are never copied. Left out at every depth outside romfs/ and
//!   exefs/: hidden entries (a leading `.`, or the Windows hidden attribute except on romfs/, exefs/, META_FILES and README_FILES at the
//!   mod's top) and `__MACOSX`. A folder inside a mod that holds its own romfs/ or exefs/ is copied with the mod like any other folder
//!   (by its layout it may be an optional variant, or data the mod's own code reads, so nothing is dropped; the game does not load it
//!   from there), bound apart from the other extras (by MAX_*, as an archive is), and is also offered as a mod of its own: not picked
//!   by default, named after the outer mod, without a download's page details (Candidate::inside). The names the launcher itself
//!   uses inside a mod folder are reserved (see META_FILES);
//! - case (plan, CaseMap; names compared about as NTFS does, see fold): a mod installs the same on every file system, as Windows always
//!   installed it. Folders whose names differ only in case are one folder (romfs/ and exefs/ named in lower case, as the game looks for
//!   them; another folder spelt as it first appears in an archive, or, in a local folder on a case-sensitive file system, as the first of
//!   its spellings by byte order). Two files, or a file and a folder, at the same path ignoring case are refused, and only when they are
//!   in what a picked mod installs (not in a mod not picked, outside every mod, or in what is left out);
//! - the preview counts what is installed (files and bytes) and what the game uses (patches and DLLs in exefs/);
//! - nothing happens while the game or Set up runs (main.rs).
//! Like Eden's installer, a pack holding several mods installs each as its own folder.

use std::collections::HashMap;
use std::fs::{self, File};
use std::io::{self, Read};
use std::path::{Component, Path, PathBuf};
use std::sync::atomic::{AtomicU64, Ordering};
use std::sync::Mutex;

use serde::{Deserialize, Serialize};

const MAX_FILES: usize = 100_000;
const MAX_BYTES: u64 = 8 * 1024 * 1024 * 1024; // 8 GiB unpacked
const MAX_NAME: usize = 100;
const STAGE_PREFIX: &str = ".oc-install-";
/// The folders that make a folder a mod, as on Eden (file_sys/patch_manager.cpp): data layers romfs/ and romfslite/, romfs_ext/ (.stub
/// removes a file, .ips patches one) and exefs/.
const MOD_PARTS: &[&str] = &["romfs", "romfslite", "romfs_ext", "exefs"];
const MAX_DEPTH: usize = 5;
/// What a mod may hold besides romfs/ and exefs/ (a local folder is not bound by the unpack limits above, and it is copied).
const EXTRA_MAX_FILES: u64 = 20_000;
const EXTRA_MAX_BYTES: u64 = 2 * 1024 * 1024 * 1024; // 2 GiB
/// The files the launcher writes into or reads from a mod folder (mods.rs, mod_browse.rs, the game's Mods menu): they must be regular
/// files, and are installed under these lower-case names (so the launcher finds them on any file system).
const META_FILES: &[&str] = &["mod.json", "mod.ini", "source.json", "thumb.png", "thumb.jpg", "thumb.jpeg", "thumb.webp"];
/// Also installed in lower case, as before (not read by the launcher).
const README_FILES: &[&str] = &["readme.txt", "readme.md"];
/// The launcher's temporary files in a mod folder (mods.rs write_state): never copied.
const TEMP_FILES: &[&str] = &["mod.ini.tmp"];

static NEXT: AtomicU64 = AtomicU64::new(1);

/// What a long step is doing (a download, unpacking an archive, copying mods in), for the Mods page's progress bar: the page asks
/// for it a few times a second while it waits (mods_progress). `total` is 0 when it isn't known (a .7z's unpacked size).
#[derive(Serialize, Clone, Debug, Default)]
pub struct Progress {
    pub stage: String,
    pub done: u64,
    pub total: u64,
}

static PROGRESS: Mutex<Option<Progress>> = Mutex::new(None);

pub fn progress() -> Option<Progress> {
    PROGRESS.lock().ok().and_then(|p| p.clone())
}

pub(crate) fn set_progress(stage: &str, done: u64, total: u64) {
    if let Ok(mut p) = PROGRESS.lock() {
        *p = Some(Progress { stage: stage.into(), done, total });
    }
}

fn add_progress(n: u64) {
    if let Ok(mut p) = PROGRESS.lock() {
        if let Some(p) = p.as_mut() {
            p.done += n;
        }
    }
}

/// Clears the progress when the step ends, however it ends.
pub(crate) struct ProgressScope;

impl Drop for ProgressScope {
    fn drop(&mut self) {
        if let Ok(mut p) = PROGRESS.lock() {
            *p = None;
        }
    }
}

struct Session {
    /// Where the mods are read from: the staging folder of an archive, or the source folder itself.
    root: PathBuf,
    /// The staging folder to remove afterwards (archives only).
    staging: Option<PathBuf>,
    /// What the archive could not unpack (see CaseMap).
    clashes: Clashes,
    /// A download from the Browse tab (mod_browse.rs): what to write into the installed mod, and the download folder to remove.
    remote: Option<Remote>,
}

/// What the Browse tab knows about a downloaded mod: written into each installed mod as mod.json (when the mod has none),
/// source.json (where it came from, for "update available") and its thumbnail (when it has none).
pub struct Remote {
    pub name: String,
    pub version: Option<String>,
    pub author: Option<String>,
    pub description: Option<String>,
    pub source: serde_json::Value,
    pub thumb: Option<PathBuf>,
    pub download_dir: PathBuf,
}

impl Drop for Session {
    fn drop(&mut self) {
        if let Some(r) = &self.remote {
            let _ = fs::remove_dir_all(&r.download_dir);
        }
    }
}

static SESSIONS: Mutex<Option<HashMap<String, Session>>> = Mutex::new(None);

fn with_sessions<R>(f: impl FnOnce(&mut HashMap<String, Session>) -> R) -> R {
    let mut g = SESSIONS.lock().unwrap_or_else(|e| e.into_inner());
    f(g.get_or_insert_with(HashMap::new))
}

#[derive(Serialize, Debug)]
pub struct Candidate {
    /// The mod's folder inside the source, `/` between parts ("" for the source's top).
    pub rel: String,
    /// The folder name suggested under mods/.
    pub name: String,
    pub has_romfs: bool,
    pub has_exefs: bool,
    pub patches: u32,
    pub dlls: u32,
    pub files: u64,
    pub bytes: u64,
    /// A mod of that name is already installed (installing it again replaces it, keeping its mod.ini).
    pub exists: bool,
    /// For a mod found inside another mod's folder (an optional variant, or data that mod's code reads: the installer cannot tell
    /// which): that mod's index in `candidates`. Not picked by default.
    pub inside: Option<usize>,
}

#[derive(Serialize, Debug)]
pub struct Preview {
    pub session: String,
    pub source: String,
    pub candidates: Vec<Candidate>,
}

#[derive(Deserialize, Clone)]
pub struct Pick {
    pub rel: String,
    pub name: String,
    /// The player knows that this one takes the place of an installed folder (install_replaces). Without it, install refuses.
    #[serde(default)]
    pub replace: bool,
}

#[derive(Serialize, Debug)]
pub struct Installed {
    pub names: Vec<String>,
    /// Some of them replaced an installed folder, which is in mods-removed now.
    pub replaced: bool,
    /// One of them has exefs patches or hooks: Setup has to build the game again.
    pub needs_setup: bool,
    /// Something that did not work after the mods were installed (moving them to the top), for the page to show.
    pub note: Option<String>,
}

/// An archive entry's path, refused if it could leave the staging folder or name something Windows treats specially.
fn safe_rel(name: &str) -> Option<PathBuf> {
    let norm = name.replace('\\', "/");
    let mut out = PathBuf::new();
    for c in Path::new(&norm).components() {
        match c {
            Component::Normal(s) => {
                let s = s.to_str()?;
                if s.contains(':') || s.len() > 255 || is_device_name(s) || s.ends_with('.') || s.ends_with(' ') {
                    return None;
                }
                out.push(s);
            }
            Component::CurDir => {}
            _ => return None,
        }
    }
    (!out.as_os_str().is_empty()).then_some(out)
}

fn is_device_name(s: &str) -> bool {
    let stem = s.split('.').next().unwrap_or("").trim_end().to_ascii_uppercase();
    matches!(stem.as_str(), "CON" | "PRN" | "AUX" | "NUL" | "CONIN$" | "CONOUT$")
        || (stem.chars().count() == 4
            && (stem.starts_with("COM") || stem.starts_with("LPT"))
            && stem.chars().nth(3).is_some_and(|c| c.is_ascii_digit() || matches!(c, '¹' | '²' | '³')))
}

/// A name as compared ignoring case, about as NTFS compares names: each character by its upper case where that is one character
/// (`ς` and `σ` are the same name, `ß` and `ẞ` are not).
fn fold(s: &str) -> String {
    s.chars()
        .map(|c| {
            let mut u = c.to_uppercase();
            match (u.next(), u.next()) {
                (Some(one), None) => one,
                _ => c,
            }
        })
        .collect()
}

/// Entries an archive could not unpack because they clash in case with an earlier one (see CaseMap): the folder they were in (its
/// path in the staging folder, folded, `/` between parts, "" for the top) -> their names. Install refuses a picked mod that would hold one.
type Clashes = HashMap<String, Vec<String>>;

/// Where an archive's entries are written in the staging folder, the same on every file system and as Windows always unpacked them: a
/// folder spelt in several cases is one folder, spelt as it first appears in the archive (`A/Data/x` + `A/data/y` -> `A/Data/x`,
/// `A/Data/y`). Two files, or a file and a folder, at the same path ignoring case clash: the later entry is not unpacked but noted
/// (Clashes), so that only a picked mod holding it is refused, not the whole archive. Only an entry repeated with its whole path spelt
/// the same is written over, as before (`A/x` + `a/x` clash).
#[derive(Default)]
struct CaseMap {
    /// folded path -> (the last part as written, a folder?, the entry's own path for a file)
    seen: HashMap<String, (String, bool, String)>,
    clashes: Clashes,
}

impl CaseMap {
    /// The path to unpack `rel` to, or None when it clashes (and is noted).
    fn place(&mut self, rel: &Path, is_dir: bool) -> Option<PathBuf> {
        let parts: Vec<String> = rel.components().map(|c| c.as_os_str().to_string_lossy().into_owned()).collect();
        let whole = parts.join("/");
        let (mut key, mut out) = (String::new(), PathBuf::new());
        for (i, s) in parts.iter().enumerate() {
            let dir = is_dir || i + 1 < parts.len();
            let parent = key.clone();
            if !key.is_empty() {
                key.push('/');
            }
            key.push_str(&fold(s));
            match self.seen.get(&key) {
                Some((spelt, true, _)) if dir => out.push(spelt),
                Some((_, false, own)) if !dir && *own == whole => out.push(s),
                Some(_) => {
                    let left = self.clashes.entry(parent).or_default();
                    if !left.contains(s) {
                        left.push(s.clone());
                    }
                    return None;
                }
                None => {
                    self.seen.insert(key.clone(), (s.clone(), dir, if dir { String::new() } else { whole.clone() }));
                    out.push(s);
                }
            }
        }
        Some(out)
    }
}

/// Copies at most `left` bytes from `r` into a new file; the error names the cap when the entry is larger.
fn copy_capped(r: &mut dyn Read, out: &Path, left: u64) -> Result<u64, String> {
    if let Some(p) = out.parent() {
        fs::create_dir_all(p).map_err(|e| format!("Could not create a folder: {e}"))?;
    }
    let mut f = File::create(out).map_err(|e| format!("Could not unpack a file: {e}"))?;
    let mut r = r.take(left.saturating_add(1));
    let mut buf = [0u8; 64 * 1024];
    let mut n = 0u64;
    loop {
        let k = match r.read(&mut buf) {
            Ok(0) => break,
            Ok(k) => k,
            Err(e) if e.kind() == io::ErrorKind::Interrupted => continue,
            Err(e) => return Err(format!("Could not unpack a file: {e}")),
        };
        io::Write::write_all(&mut f, &buf[..k]).map_err(|e| format!("Could not unpack a file: {e}"))?;
        n += k as u64;
        add_progress(k as u64);
        if n > left {
            return Err("The archive unpacks to more than 8 GB: not installed.".into());
        }
    }
    Ok(n)
}

fn unpack_zip(archive: &Path, dest: &Path) -> Result<Clashes, String> {
    let f = File::open(archive).map_err(|e| format!("Could not open the archive: {e}"))?;
    let mut zip = zip::ZipArchive::new(f).map_err(|e| format!("Not a .zip archive this launcher can read: {e}"))?;
    if zip.len() > MAX_FILES {
        return Err("The archive holds too many files.".into());
    }
    // for the progress bar only: the sizes the entries claim (the copy itself is capped whatever they say)
    let claimed: u64 = (0..zip.len()).filter_map(|i| zip.by_index_raw(i).ok().map(|e| e.size())).fold(0u64, |a, b| a.saturating_add(b));
    set_progress("unpack", 0, claimed.min(MAX_BYTES));
    let mut map = CaseMap::default();
    let mut total = 0u64;
    for i in 0..zip.len() {
        let mut e = zip.by_index(i).map_err(|e| format!("Could not read the archive: {e}"))?;
        if e.is_symlink() {
            continue;
        }
        let Some(rel) = safe_rel(e.name()) else { return Err(format!("The archive holds an unsafe path ({}): not installed.", e.name())) };
        let Some(rel) = map.place(&rel, e.is_dir()) else { continue };
        let out = dest.join(rel);
        if e.is_dir() {
            fs::create_dir_all(&out).map_err(|e| format!("Could not create a folder: {e}"))?;
            continue;
        }
        total += copy_capped(&mut e, &out, MAX_BYTES - total)?;
    }
    Ok(map.clashes)
}

fn unpack_7z(archive: &Path, dest: &Path) -> Result<Clashes, String> {
    let mut files = 0usize;
    let mut total = 0u64;
    let mut why: Option<String> = None;
    let mut map = CaseMap::default();
    set_progress("unpack", 0, 0);
    let res = sevenz_rust2::decompress_file_with_extract_fn(archive, dest, |entry, reader, _| {
        let fail = |w: &mut Option<String>, m: String| {
            *w = Some(m.clone());
            Err(sevenz_rust2::Error::Other(m.into()))
        };
        if entry.is_anti_item() {
            return Ok(true);
        }
        let Some(rel) = safe_rel(entry.name()) else { return fail(&mut why, format!("The archive holds an unsafe path ({}): not installed.", entry.name())) };
        if !entry.is_directory() {
            files += 1;
            if files > MAX_FILES {
                return fail(&mut why, "The archive holds too many files.".into());
            }
        }
        let Some(rel) = map.place(&rel, entry.is_directory()) else {
            // not unpacked; its data still counts towards the cap (the decoder reads what is left unread)
            let left = MAX_BYTES - total;
            match io::copy(&mut reader.take(left.saturating_add(1)), &mut io::sink()) {
                Ok(n) if n > left => return fail(&mut why, "The archive unpacks to more than 8 GB: not installed.".into()),
                Ok(n) => total += n,
                Err(e) => return fail(&mut why, format!("Could not unpack a file: {e}")),
            }
            return Ok(true);
        };
        let out = dest.join(rel);
        if entry.is_directory() {
            fs::create_dir_all(&out).map_err(|e| sevenz_rust2::Error::Io(e, "".into()))?;
            return Ok(true);
        }
        match copy_capped(reader, &out, MAX_BYTES - total) {
            Ok(n) => total += n,
            Err(m) => return fail(&mut why, m),
        }
        Ok(true)
    });
    if let Some(m) = why {
        return Err(m);
    }
    res.map_err(|e| format!("Could not unpack the .7z archive: {e}"))?;
    Ok(map.clashes)
}

/// Removes links an unpacker may have made (junctions, symlinks), so nothing in the staging folder points outside it.
fn drop_links(dir: &Path) {
    let Ok(rd) = fs::read_dir(dir) else { return };
    for e in rd.flatten() {
        let Ok(ft) = e.file_type() else { continue };
        if ft.is_symlink() {
            let _ = fs::remove_file(e.path()).or_else(|_| fs::remove_dir(e.path()));
        } else if ft.is_dir() {
            drop_links(&e.path());
        }
    }
}

fn child_ci(dir: &Path, want: &str) -> Option<PathBuf> {
    fs::read_dir(dir).ok()?.flatten().find_map(|e| {
        let ft = e.file_type().ok()?;
        (ft.is_dir() && !ft.is_symlink() && e.file_name().to_string_lossy().eq_ignore_ascii_case(want)).then(|| e.path())
    })
}

/// The DLC a mod found at `rel` in a source is for: the last folder of its path named after one of the game's DLC data IDs
/// (upper case), as the game reads mods/<data id>/<name>/. Install puts such a mod in mods/<data id>/, not at the top of mods/.
fn dlc_dir_of(rel: &str) -> Option<String> {
    rel.split('/')
        .filter(|s| s.len() == 16 && s.bytes().all(|c| c.is_ascii_hexdigit()))
        .filter(|s| u64::from_str_radix(s, 16).is_ok_and(crate::setup::is_dlc_id))
        .last()
        .map(|s| s.to_ascii_uppercase())
}

/// The mod folders directly in `dir` by their plain name (no `-`/`_` off prefix, no NN- order prefix, lower case) -> folder name.
fn installed_in(dir: &Path) -> Vec<(String, String)> {
    fs::read_dir(dir)
        .map(|rd| {
            rd.flatten()
                .filter(|e| e.path().is_dir())
                .map(|e| e.file_name().to_string_lossy().into_owned())
                .filter(|n| !n.starts_with('.'))
                .map(|n| (crate::mods::strip_order_prefix(n.trim_start_matches(['-', '_'])).to_ascii_lowercase(), n))
                .collect()
        })
        .unwrap_or_default()
}

/// mods/<data id>/ for a DLC's mods: an existing folder of that ID in any case (the game reads either), else the upper-case name.
fn dlc_folder(mods_dir: &Path, id: &str) -> PathBuf {
    fs::read_dir(mods_dir)
        .ok()
        .and_then(|rd| rd.flatten().find(|e| e.path().is_dir() && e.file_name().to_string_lossy().eq_ignore_ascii_case(id)).map(|e| e.path()))
        .unwrap_or_else(|| mods_dir.join(id))
}

/// A mod's folder: it holds romfs/, romfslite/, romfs_ext/ or exefs/ (any case; Eden reads all four), or unpacking left one out of it for a clash in case (so that install
/// names the clash instead of the mod not being listed). `key` is the folder's path in the source, folded (see Clashes).
fn is_mod(d: &Path, key: &str, clashes: &Clashes) -> bool {
    MOD_PARTS.iter().any(|p| child_ci(d, p).is_some())
        || clashes.get(key).is_some_and(|left| left.iter().any(|n| matches!(fold(n).as_str(), "ROMFS" | "ROMFSLITE" | "ROMFS_EXT" | "EXEFS")))
}

/// The mods inside a source (rel, folder, the index of the mod it is inside): folders holding romfs/ or exefs/ (is_mod), up to 5
/// levels down; hidden ones, `__MACOSX` and other titles' ID folders are skipped. A mod's romfs/ and exefs/ are not searched, its other
/// folders are: a mod found there is listed too, marked as inside the outer mod (which copies it anyway).
fn find_mods(root: &Path, clashes: &Clashes) -> Vec<(String, PathBuf, Option<usize>)> {
    let mut out = Vec::new();
    type Found = Vec<(String, PathBuf, Option<usize>)>;
    fn rec(d: &Path, rel: &str, inside: Option<usize>, depth: usize, clashes: &Clashes, out: &mut Found) {
        let here = is_mod(d, &fold(rel), clashes);
        let inner = if here { Some(out.len()) } else { inside };
        if here {
            out.push((rel.to_string(), d.to_path_buf(), inside));
        }
        if depth >= MAX_DEPTH {
            return;
        }
        let Ok(rd) = fs::read_dir(d) else { return };
        let mut subs: Vec<_> = rd.flatten().filter(|e| e.file_type().map(|t| t.is_dir() && !t.is_symlink()).unwrap_or(false)).collect();
        subs.sort_by_key(|e| e.file_name());
        for e in subs {
            let n = e.file_name().to_string_lossy().into_owned();
            if n.starts_with('.') || n == "__MACOSX" {
                continue;
            }
            if here && MOD_PARTS.iter().any(|p| n.eq_ignore_ascii_case(p)) {
                continue;
            }
            // inside a mod, only what its install copies (not Windows-hidden folders either)
            if inner.is_some() && is_hidden(&e, false) {
                continue;
            }
            // another title's ID folder is skipped; the game's own and its DLC data IDs (mods for a DLC, mods/<data id>/<name>) are read
            if n.len() == 16 && n.bytes().all(|c| c.is_ascii_hexdigit()) && !u64::from_str_radix(&n, 16).is_ok_and(|id| id == crate::setup::PROGRAM_ID || crate::setup::is_dlc_id(id)) {
                continue;
            }
            let r = if rel.is_empty() { n.clone() } else { format!("{rel}/{n}") };
            rec(&e.path(), &r, inner, depth + 1, clashes, out);
        }
    }
    rec(root, "", None, 0, clashes, &mut out);
    out
}

/// A folder name for mods/: what the player typed, made safe (no path separators or reserved characters, not hidden, not too long).
pub fn clean_name(raw: &str) -> String {
    let mut s: String = raw
        .chars()
        .map(|c| if c.is_control() || matches!(c, '/' | '\\' | ':' | '*' | '?' | '"' | '<' | '>' | '|') { ' ' } else { c })
        .collect::<String>()
        .split_whitespace()
        .collect::<Vec<_>>()
        .join(" ");
    s = s.trim_start_matches('.').trim_end_matches(['.', ' ']).to_string();
    if s.chars().count() > MAX_NAME {
        s = s.chars().take(MAX_NAME).collect::<String>().trim_end_matches(['.', ' ']).to_string();
    }
    if s.is_empty() || is_device_name(&s) {
        s = format!("Mod {s}").trim().to_string();
    }
    s
}

/// The suggested name of a mod found at `rel` in a source called `stem`: mod.json's name, else the mod's folder name, else (a title-ID
/// folder or the source's top) the source's name.
fn suggest(dir: &Path, rel: &str, stem: &str) -> String {
    #[derive(Deserialize, Default)]
    struct M {
        name: Option<String>,
    }
    let m: M = fs::read(dir.join("mod.json")).ok().and_then(|b| serde_json::from_slice(&b).ok()).unwrap_or_default();
    if let Some(n) = m.name.filter(|n| !n.trim().is_empty()) {
        return clean_name(&n);
    }
    let leaf = rel.rsplit('/').next().unwrap_or("");
    let leaf = if leaf.len() == 16 && leaf.bytes().all(|c| c.is_ascii_hexdigit()) { "" } else { leaf };
    let leaf = if leaf.eq_ignore_ascii_case("contents") || leaf.eq_ignore_ascii_case("atmosphere") { "" } else { leaf };
    clean_name(if leaf.is_empty() { stem } else { leaf })
}

/// Left over by a launcher that closed half way (called under the write lock, so no install of this launcher is running): staging
/// folders of sessions that are not open any more and half-copied new mods are removed; a mod that was being replaced
/// (`.oc-install-old-<pid>-<n>-<name>`) gets its name back if no folder took it, else goes to mods-removed.
fn clean_stale(mods_dir: &Path) {
    let removed = removed_dir(mods_dir);
    clean_stale_in(mods_dir, &removed);
    // a DLC's mods are installed in mods/<data id>/ (install), with their staging folders there
    let Ok(rd) = fs::read_dir(mods_dir) else { return };
    for e in rd.flatten() {
        let n = e.file_name().to_string_lossy().into_owned();
        if n.len() == 16 && u64::from_str_radix(&n, 16).is_ok_and(crate::setup::is_dlc_id) && e.path().is_dir() {
            clean_stale_in(&e.path(), &removed);
        }
    }
}

/// Where a replaced mod goes: mods-removed next to the mods folder, as the Trinity page keeps an old Trinity (trinity.rs swap_in).
fn removed_dir(mods_dir: &Path) -> PathBuf {
    mods_dir.parent().unwrap_or(mods_dir).join("mods-removed")
}

/// Moves the folder `old` (the mod `name` before it was replaced) into `removed` as <name>-<seconds since 1970>. When it cannot be
/// moved or copied there it stays in the mods folder, hidden, as `.oc-install-kept-...` (so clean_stale does not take it for a mod whose
/// replacement was cut short), and the next install tries again: a replaced mod is never deleted. The error says where it is.
fn keep_removed(old: &Path, name: &str, removed: &Path) -> Result<(), String> {
    move_removed(old, name, removed).map_err(|e| {
        let kept = old.with_file_name(format!("{STAGE_PREFIX}kept-{}-{}-{name}", std::process::id(), NEXT.fetch_add(1, Ordering::Relaxed)));
        let at = if fs::rename(old, &kept).is_ok() { kept } else { old.to_path_buf() };
        format!("{e}. It is still in {}", at.display())
    })
}

fn move_removed(old: &Path, name: &str, removed: &Path) -> Result<(), String> {
    fs::create_dir_all(removed).map_err(|e| format!("cannot create {}: {e}", removed.display()))?;
    let now = std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).map(|d| d.as_secs()).unwrap_or(0);
    let mut to = removed.join(format!("{name}-{now}"));
    let mut n = 2;
    while to.exists() {
        to = removed.join(format!("{name}-{now}-{n}"));
        n += 1;
    }
    if fs::rename(old, &to).is_ok() {
        return Ok(());
    }
    // a mods folder linked to another drive: copied under a hidden name first, so a copy cut short is not taken for the whole mod, and
    // removed only once every file is there
    let part = removed.join(format!(".copying-{name}-{now}-{n}"));
    if let Err(e) = copy_all(old, &part).and_then(|_| fs::rename(&part, &to).map_err(|e| e.to_string())) {
        let _ = fs::remove_dir_all(&part);
        return Err(format!("cannot copy it to {}: {e}", removed.display()));
    }
    // what cannot be removed now (a file held open) goes with the next clean_stale: the copy is whole
    let rest = old.with_file_name(format!("{STAGE_PREFIX}copied-{}-{}", std::process::id(), NEXT.fetch_add(1, Ordering::Relaxed)));
    let _ = fs::remove_dir_all(if fs::rename(old, &rest).is_ok() { &rest } else { old });
    Ok(())
}

/// Gives the mods whose replacement was cut short their names back (`.oc-install-old-<pid>-<n>-<name>` with no folder of that name);
/// the count. Called under the write lock.
pub(crate) fn recover_old(mods_dir: &Path) -> u32 {
    let mut n = 0;
    for e in fs::read_dir(mods_dir).into_iter().flatten().flatten() {
        let file = e.file_name().to_string_lossy().into_owned();
        let Some(name) = file.strip_prefix(STAGE_PREFIX).and_then(|r| r.strip_prefix("old-")).and_then(|t| t.splitn(3, '-').nth(2)) else { continue };
        n += (!name.is_empty() && !mods_dir.join(name).exists() && fs::rename(e.path(), mods_dir.join(name)).is_ok()) as u32;
    }
    n
}

/// A copy of a folder with everything in it, or an error (a link inside is one too: it would be lost).
fn copy_all(from: &Path, to: &Path) -> Result<(), String> {
    fs::create_dir_all(to).map_err(|e| e.to_string())?;
    for e in fs::read_dir(from).map_err(|e| e.to_string())? {
        let e = e.map_err(|e| e.to_string())?;
        let t = e.file_type().map_err(|e| e.to_string())?;
        let dst = to.join(e.file_name());
        if t.is_dir() {
            copy_all(&e.path(), &dst)?;
        } else if t.is_file() {
            fs::copy(e.path(), &dst).map_err(|err| format!("{}: {err}", e.path().display()))?;
        } else {
            return Err(format!("{} is a link", e.path().display()));
        }
    }
    Ok(())
}

/// The installed folder a mod installed into `dir` as `name` would replace: the one of that name, else the one with the same plain name
/// (off or numbered: `03-Name` for `Name`), as the names suggested by the preview find it. A name typed with a number of its own is only
/// that folder: `32-9 UI` does not replace `21-9 UI`.
fn taken_by(dir: &Path, name: &str) -> Option<String> {
    let same = installed_in(dir);
    let plain = name.trim_start_matches(['-', '_']).to_lowercase();
    same.iter()
        .find(|(_, n)| n == name)
        .or_else(|| same.iter().find(|(_, n)| n.to_lowercase() == name.to_lowercase()))
        .or_else(|| same.iter().find(|(p, _)| p.to_lowercase() == plain))
        .map(|(_, n)| n.clone())
        .or_else(|| dir.join(name).exists().then(|| name.to_string()))
}

/// For each pick, the installed folder it would replace under the name given (None: it is new, or the name is not one install takes).
/// The page asks the player before it installs over one.
pub fn install_replaces(mods_dir: &Path, picks: &[Pick]) -> Vec<Option<String>> {
    picks
        .iter()
        .map(|p| {
            let name = clean_name(&p.name);
            if name != p.name.trim() {
                return None;
            }
            match dlc_dir_of(&p.rel) {
                Some(d) => taken_by(&dlc_folder(mods_dir, &d), &name),
                None => taken_by(mods_dir, &name),
            }
        })
        .collect()
}

fn clean_stale_in(mods_dir: &Path, removed: &Path) {
    recover_old(mods_dir);
    let open: Vec<PathBuf> = with_sessions(|s| s.values().filter_map(|x| x.staging.clone()).collect());
    let Ok(rd) = fs::read_dir(mods_dir) else { return };
    for e in rd.flatten() {
        let n = e.file_name().to_string_lossy().into_owned();
        let Some(rest) = n.strip_prefix(STAGE_PREFIX) else { continue };
        if open.contains(&e.path()) {
            continue;
        }
        let old = rest.strip_prefix("old-");
        if let Some(tail) = old.or(rest.strip_prefix("kept-")) {
            // <pid>-<n>-<name>
            let name = tail.splitn(3, '-').nth(2).filter(|n| !n.is_empty()).unwrap_or("mod");
            // an old- one with no folder of its name could not be given it back just now (recover_old): left for the next time
            if old.is_none() || mods_dir.join(name).exists() {
                let _ = keep_removed(&e.path(), name, removed);
            }
            continue;
        }
        let _ = fs::remove_dir_all(e.path());
    }
}

/// Looks into an archive or a folder and lists the mods in it. An archive is unpacked into mods/.oc-install-N/ (the runtime skips
/// hidden folders), which stays until install or cancel.
pub fn inspect(mods_dir: &Path, source: &Path) -> Result<Preview, String> {
    inspect_with(mods_dir, source, None)
}

/// inspect() of an archive the Browse tab downloaded; its download folder goes when the session ends (or now, on an error).
pub fn inspect_remote(mods_dir: &Path, archive: &Path, remote: Remote) -> Result<Preview, String> {
    let dl = remote.download_dir.clone();
    let r = inspect_with(mods_dir, archive, Some(remote));
    if r.is_err() {
        let _ = fs::remove_dir_all(dl);
    }
    r
}

fn inspect_with(mods_dir: &Path, source: &Path, remote: Option<Remote>) -> Result<Preview, String> {
    let _g = crate::mods::write_lock();
    let _p = ProgressScope;
    fs::create_dir_all(mods_dir).map_err(|e| format!("Could not create the mods folder: {e}"))?;
    clean_stale(mods_dir);
    let stem = source.file_stem().map(|s| s.to_string_lossy().into_owned()).unwrap_or_else(|| "Mod".into());
    let (root, staging, clashes) = if source.is_dir() {
        let (cs, cm) = (source.canonicalize().map_err(|e| e.to_string())?, mods_dir.canonicalize().map_err(|e| e.to_string())?);
        if cs.starts_with(&cm) || cm.starts_with(&cs) {
            return Err("Choose a folder outside the mods folder (a mod already in it is already installed).".into());
        }
        (source.to_path_buf(), None, Clashes::new())
    } else {
        let ext = source.extension().map(|e| e.to_string_lossy().to_ascii_lowercase()).unwrap_or_default();
        let id = NEXT.fetch_add(1, Ordering::Relaxed);
        let stage = mods_dir.join(format!("{STAGE_PREFIX}{}-{id}", std::process::id()));
        fs::create_dir_all(&stage).map_err(|e| format!("Could not create a staging folder: {e}"))?;
        let r = match ext.as_str() {
            "zip" => unpack_zip(source, &stage),
            "7z" => unpack_7z(source, &stage),
            "rar" => Err("RAR archives are not supported: unpack it with your archive tool and install the folder.".into()),
            _ => Err("Choose a .zip or .7z archive, or a folder.".into()),
        };
        let clashes = match r {
            Ok(c) => c,
            Err(e) => {
                let _ = fs::remove_dir_all(&stage);
                return Err(e);
            }
        };
        drop_links(&stage);
        (stage.clone(), Some(stage), clashes)
    };
    let found = find_mods(&root, &clashes);
    if found.is_empty() {
        if let Some(s) = &staging {
            let _ = fs::remove_dir_all(s);
        }
        return Err("No mod found in it: a mod is a folder holding romfs and/or exefs.".into());
    }
    // installed top-level folders by their plain name (no `-`/`_` off prefix, no NN- order prefix): installing a mod of that name
    // again replaces that folder, under its own name, so its place in the order and its on / off stay
    let installed = installed_in(mods_dir);
    let mut candidates = Vec::new();
    for (rel, dir, inside) in found {
        let plain = suggest(&dir, &rel, &stem);
        let same = match dlc_dir_of(&rel) {
            // a DLC's mod goes in mods/<data id>/: the same plain name there (off or numbered too) is the same mod
            Some(d) => installed_in(&dlc_folder(mods_dir, &d)).into_iter().find(|(p, _)| *p == plain.to_ascii_lowercase()).map(|(_, n)| n),
            None => installed.iter().find(|(p, _)| *p == plain.to_ascii_lowercase()).map(|(_, n)| n.clone()),
        };
        let name = same.clone().unwrap_or(plain);
        // what install copies and the game uses (a mod it cannot install shows its counts too: install gives the reason)
        let p = plan(&dir, &fold(&rel), &clashes);
        candidates.push(Candidate {
            exists: same.is_some(),
            has_romfs: ["romfs", "romfslite", "romfs_ext"].iter().any(|p| child_ci(&dir, p).is_some()),
            has_exefs: child_ci(&dir, "exefs").is_some(),
            patches: p.patches,
            dlls: p.dlls,
            files: p.files_n,
            bytes: p.bytes,
            rel,
            name,
            inside,
        });
    }
    let session = format!("s{}", NEXT.fetch_add(1, Ordering::Relaxed));
    // a download holding a single mod takes the name it has on its page (over its mod.json's), so the same mod downloaded again
    // finds and replaces the folder it was installed to
    if let Some(r) = &remote {
        if candidates.iter().filter(|c| c.inside.is_none()).count() == 1 && !candidates[0].exists {
            let plain = clean_name(&r.name);
            if let Some((_, n)) = installed.iter().find(|(p, _)| *p == plain.to_ascii_lowercase()) {
                candidates[0].name = n.clone();
                candidates[0].exists = true;
            } else {
                candidates[0].name = plain;
            }
        }
    }
    // a mod inside another one is named after it ("Outer - Optional"), not by its own mod.json, which is often the outer one's copy:
    // installing it must not replace the outer mod
    for i in 0..candidates.len() {
        let Some(o) = candidates[i].inside else { continue };
        let leaf = candidates[i].rel.rsplit('/').next().unwrap_or("").to_string();
        let plain = clean_name(&format!("{} - {leaf}", candidates[o].name));
        let same = installed.iter().find(|(p, _)| *p == plain.to_ascii_lowercase()).map(|(_, n)| n.clone());
        candidates[i].exists = same.is_some();
        candidates[i].name = same.unwrap_or(plain);
    }
    with_sessions(|s| s.insert(session.clone(), Session { root, staging, clashes, remote }));
    Ok(Preview { session, source: source.to_string_lossy().into_owned(), candidates })
}

pub fn cancel(session: &str) {
    let _g = crate::mods::write_lock();
    cancel_locked(session);
}

fn cancel_locked(session: &str) {
    if let Some(mut s) = with_sessions(|m| m.remove(session)) {
        // Session has a Drop (it removes a download's folder), so the staging folder is taken out, not moved out
        if let Some(st) = s.staging.take() {
            let _ = fs::remove_dir_all(st);
        }
    }
}

/// A name that is never part of a mod's own content: a leading `.` (`.git`, `._x`, our own staging folders) and `__MACOSX`.
fn hidden_name(n: &str) -> bool {
    n.starts_with('.') || n == "__MACOSX"
}

/// Hidden entries are not part of a mod's own content: hidden_name, and (on Windows) the hidden attribute (`desktop.ini`, `Thumbs.db`),
/// except with `keep_attr` (the files at the mod's top that the launcher or the player reads, META_FILES and README_FILES, copied
/// whatever their attribute, as before).
fn is_hidden(e: &fs::DirEntry, keep_attr: bool) -> bool {
    if hidden_name(&e.file_name().to_string_lossy()) {
        return true;
    }
    #[cfg(windows)]
    {
        use std::os::windows::fs::MetadataExt;
        if !keep_attr && e.metadata().is_ok_and(|m| m.file_attributes() & 0x2 != 0) {
            return true;
        }
    }
    #[cfg(not(windows))]
    let _ = keep_attr;
    false
}

/// Which part of a mod a folder is in.
#[derive(Clone, Copy, PartialEq, Debug)]
enum Part {
    /// the mod's own folder
    Top,
    Romfs,
    Exefs,
    /// anything else: the mod's other folders
    Extra,
}

/// One mod's content as install_one copies it, worked out before anything is written; the preview shows its counts.
#[derive(Default, Debug)]
struct Plan {
    /// Folders to create in the new mod folder, each after its parent.
    dirs: Vec<PathBuf>,
    /// (where a file goes in the new mod folder, where it is).
    files: Vec<(PathBuf, PathBuf)>,
    /// Every file copied, and its bytes.
    files_n: u64,
    bytes: u64,
    /// The part of that outside romfs/ and exefs/ (bound by EXTRA_MAX_*), but for folders holding their own romfs/ or exefs/
    /// (variants: bound together by MAX_FILES / MAX_BYTES, as an archive is, since one variant alone can be a whole texture pack).
    extra_files: u64,
    extra_bytes: u64,
    variant_files: u64,
    variant_bytes: u64,
    /// >0 while walking inside such a folder.
    in_variant: u32,
    /// exefs/ patches (.ips .ips32 .pchtxt .sites: Set up builds them in) and code mods (.dll), as the game uses them.
    patches: u32,
    dlls: u32,
    /// Why it cannot be installed (the first reason found).
    problem: Option<String>,
}

/// What a mod's folder `src` would install (see the module header for the rules). `key` is the mod's path in the source, folded, to
/// find what unpacking left out of it (`clashes`).
fn plan(src: &Path, key: &str, clashes: &Clashes) -> Plan {
    let mut p = Plan::default();
    p.walk(&[src.to_path_buf()], Path::new(""), key, Part::Top, clashes);
    p
}

struct Entry {
    /// folded (fold), to group and sort by
    key: String,
    /// in lower case, to compare with the reserved names
    lower: String,
    name: std::ffi::OsString,
    path: PathBuf,
    dir: bool,
    len: u64,
}

impl Plan {
    fn fail(&mut self, m: String) {
        if self.problem.is_none() {
            self.problem = Some(m);
        }
    }

    /// One folder of the new mod (`dest`, "" for its top), read from `srcs`: one folder, or several spelt differently (only on a
    /// case-sensitive file system) whose entries merge.
    fn walk(&mut self, srcs: &[PathBuf], dest: &Path, key: &str, part: Part, clashes: &Clashes) {
        let filtered = matches!(part, Part::Top | Part::Extra);
        let mut all = Vec::new();
        for s in srcs {
            let rd = match fs::read_dir(s) {
                Ok(rd) => rd,
                Err(e) => {
                    self.fail(format!("Could not read {}: {e}", s.display()));
                    continue;
                }
            };
            for e in rd {
                let e = match e {
                    Ok(e) => e,
                    Err(err) => {
                        self.fail(format!("Could not read {}: {err}", s.display()));
                        continue;
                    }
                };
                let ft = match e.file_type() {
                    Ok(t) => t,
                    Err(err) => {
                        self.fail(format!("Could not read {}: {err}", e.path().display()));
                        continue;
                    }
                };
                // links (symlinks, junctions) are never copied; hard-linked files are copied by value
                if ft.is_symlink() {
                    continue;
                }
                let name = e.file_name();
                let lower = name.to_string_lossy().to_lowercase();
                // at the top, the parts and the files the launcher or the player reads are kept whatever their Windows attribute
                let read_by_name = part == Part::Top
                    && (MOD_PARTS.contains(&lower.as_str()) || META_FILES.contains(&lower.as_str()) || README_FILES.contains(&lower.as_str()));
                if (filtered && is_hidden(&e, read_by_name)) || (part == Part::Top && TEMP_FILES.contains(&lower.as_str())) {
                    continue;
                }
                let len = if ft.is_dir() {
                    0
                } else {
                    match e.metadata() {
                        Ok(m) => m.len(),
                        Err(err) => {
                            self.fail(format!("Could not read {}: {err}", e.path().display()));
                            continue;
                        }
                    }
                };
                all.push(Entry { key: fold(&name.to_string_lossy()), lower, name, path: e.path(), dir: ft.is_dir(), len });
            }
        }
        // what unpacking left out of this folder: it clashed with an entry here
        if let Some(left) = clashes.get(key) {
            for n in left {
                if (filtered && hidden_name(n)) || (part == Part::Top && TEMP_FILES.contains(&n.to_lowercase().as_str())) {
                    continue;
                }
                self.fail(format!("The mod holds two entries at {} (the same path, ignoring case): not installed.", dest.join(n).display()));
            }
        }
        // the same order on every file system and every run: by name ignoring case, then by its bytes
        all.sort_by(|a, b| a.key.cmp(&b.key).then_with(|| a.name.as_encoded_bytes().cmp(b.name.as_encoded_bytes())));
        let mut i = 0;
        while i < all.len() {
            let n = all[i..].iter().take_while(|x| x.key == all[i].key).count();
            let group = &all[i..i + n];
            i += n;
            let first = &group[0];
            if n > 1 && group.iter().any(|x| !x.dir) {
                self.fail(format!(
                    "The mod holds two entries at {} and {} (the same path, ignoring case): not installed.",
                    dest.join(&group[0].name).display(),
                    dest.join(&group[1].name).display()
                ));
                continue;
            }
            let k = first.lower.as_str();
            let (to, sub_part) = match part {
                Part::Top if MOD_PARTS.contains(&k) => {
                    if !first.dir {
                        continue; // a file named romfs: not a part, left out as before
                    }
                    // romfslite/ and romfs_ext/ are data parts like romfs/: copied whole, outside the extras budget
                    (PathBuf::from(k), if k == "exefs" { Part::Exefs } else { Part::Romfs })
                }
                Part::Top if META_FILES.contains(&k) => {
                    if first.dir {
                        self.fail(format!("The mod's {} is not a file: not installed.", first.name.to_string_lossy()));
                        continue;
                    }
                    (PathBuf::from(k), Part::Top)
                }
                Part::Top if README_FILES.contains(&k) && !first.dir => (PathBuf::from(k), Part::Top),
                Part::Top | Part::Extra => (dest.join(&first.name), Part::Extra),
                Part::Romfs | Part::Exefs => (dest.join(&first.name), part),
            };
            if first.dir {
                let dirs: Vec<PathBuf> = group.iter().map(|x| x.path.clone()).collect();
                let sub_key = if key.is_empty() { first.key.clone() } else { format!("{key}/{}", first.key) };
                self.dirs.push(to.clone());
                let variant = sub_part == Part::Extra && dirs.iter().any(|d| MOD_PARTS.iter().any(|p| child_ci(d, p).is_some()));
                self.in_variant += variant as u32;
                self.walk(&dirs, &to, &sub_key, sub_part, clashes);
                self.in_variant -= variant as u32;
            } else {
                self.add(to, first.path.clone(), first.len, part);
            }
        }
    }

    fn add(&mut self, to: PathBuf, from: PathBuf, len: u64, part: Part) {
        self.files_n += 1;
        self.bytes += len;
        match part {
            Part::Exefs => match to.extension().map(|x| x.to_string_lossy().to_ascii_lowercase()).as_deref() {
                Some("ips" | "ips32" | "pchtxt" | "sites") => self.patches += 1,
                Some("dll") => self.dlls += 1,
                _ => {}
            },
            Part::Romfs => {}
            _ if self.in_variant > 0 => {
                self.variant_files += 1;
                self.variant_bytes += len;
                if self.variant_files > MAX_FILES as u64 {
                    return;
                }
            }
            Part::Top | Part::Extra => {
                self.extra_files += 1;
                self.extra_bytes += len;
                if self.extra_files > EXTRA_MAX_FILES {
                    return; // refused anyway: the list need not grow
                }
            }
        }
        self.files.push((to, from));
    }

    /// An error when the mod cannot be installed, or its extra content is more than the budget (per mod).
    fn check(&self, max_files: u64, max_bytes: u64) -> Result<(), String> {
        if let Some(p) = &self.problem {
            return Err(p.clone());
        }
        if self.extra_files > max_files || self.extra_bytes > max_bytes {
            return Err(format!(
                "it holds {} files / {} MB besides romfs, romfslite, romfs_ext and exefs (the limit is {max_files} files / {} MB): not installed. Put it into mods/ by hand if it should be.",
                self.extra_files,
                self.extra_bytes / 1_000_000,
                max_bytes / 1_000_000
            ));
        }
        if self.variant_files > MAX_FILES as u64 || self.variant_bytes > MAX_BYTES {
            return Err(format!(
                "its folders holding their own romfs or exefs come to {} files / {} MB (the limit is {MAX_FILES} files / {} MB): not installed. Put it into mods/ by hand if it should be.",
                self.variant_files,
                self.variant_bytes / 1_000_000,
                MAX_BYTES / 1_000_000
            ));
        }
        Ok(())
    }
}

/// What the Browse tab knows, as written into an installed mod: mod.json, source.json and the thumbnail to use.
type Meta = (serde_json::Value, serde_json::Value, Option<PathBuf>);

/// Copies one mod in, as planned (see plan), plus what the Browse tab knows (meta), into a new folder first; then a mod already there of
/// that name is swapped out (its mod.ini kept) and goes to `removed`, and the new one takes its place. Whatever fails before the swap
/// leaves mods/ as it was. Returns a note when the old one could not be moved to `removed`.
fn install_one(mods_dir: &Path, plan: &Plan, name: &str, meta: Option<&Meta>, removed: &Path) -> Result<Option<String>, String> {
    let target = mods_dir.join(name);
    let mut note = None;
    let tmp = mods_dir.join(format!("{STAGE_PREFIX}new-{}-{}", std::process::id(), NEXT.fetch_add(1, Ordering::Relaxed)));
    let r = (|| {
        fs::create_dir_all(&tmp).map_err(|e| format!("Could not create a folder: {e}"))?;
        for d in &plan.dirs {
            fs::create_dir_all(tmp.join(d)).map_err(|e| format!("Could not create a folder: {e}"))?;
        }
        for (to, from) in &plan.files {
            let k = fs::copy(from, tmp.join(to)).map_err(|e| format!("Could not copy {}: {e}", to.display()))?;
            add_progress(k);
        }
        if let Some((manifest, source, thumb)) = meta {
            if !tmp.join("mod.json").exists() {
                fs::write(tmp.join("mod.json"), serde_json::to_vec_pretty(manifest).unwrap_or_default()).map_err(|e| format!("Could not write mod.json: {e}"))?;
            }
            fs::write(tmp.join("source.json"), serde_json::to_vec_pretty(source).unwrap_or_default()).map_err(|e| format!("Could not write source.json: {e}"))?;
            let has_thumb = ["png", "jpg", "jpeg", "webp"].iter().any(|e| tmp.join(format!("thumb.{e}")).exists());
            if let (false, Some(t)) = (has_thumb, thumb) {
                if let Some(n) = t.file_name() {
                    let _ = fs::copy(t, tmp.join(n)); // a thumbnail is only decoration
                }
            }
        }
        if target.exists() {
            if target.join("mod.ini").is_file() {
                // the player's romfs / exefs switches stay; the new version's own lines (patch_rules) replace the old ones when it
                // ships a mod.ini (the player's patch_rules stays when it has none), else the old file is kept whole
                match fs::read(tmp.join("mod.ini")) {
                    Ok(new) => fs::write(tmp.join("mod.ini"), crate::mods::merged_mod_ini(&new, &target)),
                    Err(_) => fs::copy(target.join("mod.ini"), tmp.join("mod.ini")).map(|_| ()),
                }
                .map_err(|e| format!("Could not keep mod.ini: {e}"))?;
            }
            let old = mods_dir.join(format!("{STAGE_PREFIX}old-{}-{}-{name}", std::process::id(), NEXT.fetch_add(1, Ordering::Relaxed)));
            fs::rename(&target, &old).map_err(|e| format!("Could not replace {name} (is a file of it open?): {e}"))?;
            if let Err(e) = fs::rename(&tmp, &target) {
                let _ = fs::rename(&old, &target);
                return Err(format!("Could not replace {name}: {e}"));
            }
            if let Err(e) = keep_removed(&old, name, removed) {
                note = Some(format!("{name} is installed, but the version it replaced could not be moved to mods-removed: {e}."));
            }
        } else {
            fs::rename(&tmp, &target).map_err(|e| format!("Could not install {name}: {e}"))?;
        }
        Ok(note)
    })();
    if r.is_err() {
        let _ = fs::remove_dir_all(&tmp);
    }
    r
}

/// Installs the picked mods of a session under the names given, then ends the session. A mod that would take the place of an installed
/// folder is refused unless its pick says `replace`; it then keeps that folder's name (its place in the order and its on / off).
pub fn install(mods_dir: &Path, session: &str, picks: &[Pick]) -> Result<Installed, String> {
    let _g = crate::mods::write_lock();
    let (root, meta, clashes) = with_sessions(|m| {
        m.get(session).map(|s| {
            let meta = s.remote.as_ref().map(|r| {
                let mut j = serde_json::json!({ "name": r.name });
                if let Some(v) = &r.version { j["version"] = v.clone().into(); }
                if let Some(v) = &r.author { j["author"] = v.clone().into(); }
                if let Some(v) = &r.description { j["description"] = v.clone().into(); }
                (j, r.source.clone(), r.thumb.clone())
            });
            (s.root.clone(), meta, s.clashes.clone())
        })
    })
    .ok_or("That install was cancelled or has finished: look into the source again.")?;
    let mut names = Vec::new();
    let mut replaced = false;
    let mut seen = std::collections::HashSet::new();
    for p in picks {
        let mut name = clean_name(&p.name);
        if name != p.name.trim() {
            return Err(format!("\"{}\" cannot be a folder name: try \"{name}\".", p.name));
        }
        let dlc = dlc_dir_of(&p.rel);
        let dir = dlc.as_ref().map_or_else(|| mods_dir.to_path_buf(), |d| dlc_folder(mods_dir, d));
        let old = taken_by(&dir, &name);
        if let Some(old) = &old {
            if !p.replace {
                return Err(format!("{old} is already installed: give the new mod another folder name, or confirm that it replaces {old}."));
            }
            name = old.clone();
        }
        replaced |= old.is_some();
        if !seen.insert((dlc.clone(), name.to_ascii_lowercase())) {
            return Err(format!("Two mods would both be named {name}."));
        }
        let rel = if p.rel.is_empty() { PathBuf::new() } else { safe_rel(&p.rel).ok_or("That mod is not in the source.")? };
        let key = fold(&rel.components().map(|c| c.as_os_str().to_string_lossy()).collect::<Vec<_>>().join("/"));
        // inside another picked or not picked mod (a variant): the download's page describes the outer mod, not this one
        let inner = rel.ancestors().skip(1).any(|a| is_mod(&root.join(a), &fold(&a.components().map(|c| c.as_os_str().to_string_lossy()).collect::<Vec<_>>().join("/")), &clashes));
        names.push((name, root.join(rel), key, inner, dlc));
    }
    let mut done = Vec::new();
    let mut notes = Vec::new();
    let removed = removed_dir(mods_dir);
    let mut needs_setup = false;
    let _p = ProgressScope;
    // before anything is installed: every mod is still in the source, can be installed and its extra content is within the budget (so
    // a later pick cannot fail for that after earlier ones are in); the total is what install_one copies, for the progress bar
    let mut plans = Vec::new();
    let mut total = 0u64;
    for (name, src, key, _, _) in &names {
        if !is_mod(src, key, &clashes) {
            return Err(format!("{name}: that mod is not in the source any more."));
        }
        let p = plan(src, key, &clashes);
        p.check(EXTRA_MAX_FILES, EXTRA_MAX_BYTES).map_err(|e| format!("{name}: {e}"))?;
        total += p.bytes;
        plans.push(p);
    }
    set_progress("install", 0, total);
    for ((name, _, _, inner, dlc), p) in names.iter().zip(&plans) {
        // Set up has to build the game again for exefs patches (not for a patch-like file elsewhere in the mod)
        needs_setup |= p.patches > 0 && dlc.is_none();
        // a DLC's mod: in mods/<data id>/ (the game lays it over that DLC's files; a DLC mod's exefs/ is not used)
        let dir = match dlc {
            Some(d) => {
                let dir = dlc_folder(mods_dir, d);
                fs::create_dir_all(&dir).map_err(|e| format!("cannot create {}: {e}", dir.display()))?;
                dir
            }
            None => mods_dir.to_path_buf(),
        };
        let note = install_one(&dir, p, name, if *inner { None } else { meta.as_ref() }, &removed).map_err(|e| if done.is_empty() { e } else { format!("{e} ({} installed before it)", done.len()) })?;
        notes.extend(note);
        done.push(name.clone());
    }
    cancel_locked(session);
    Ok(Installed { names: done, replaced, needs_setup, note: (!notes.is_empty()).then(|| notes.join(" ")) })
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::io::Write;

    fn tmp(tag: &str) -> PathBuf {
        let d = std::env::temp_dir().join(format!("oc-install-test-{tag}-{}", std::process::id()));
        let _ = fs::remove_dir_all(&d);
        fs::create_dir_all(&d).unwrap();
        d
    }

    fn zip_of(path: &Path, files: &[(&str, &[u8])]) {
        let f = File::create(path).unwrap();
        let mut z = zip::ZipWriter::new(f);
        for (n, b) in files {
            z.start_file(*n, zip::write::SimpleFileOptions::default()).unwrap();
            z.write_all(b).unwrap();
        }
        z.finish().unwrap();
    }

    #[test]
    fn names_are_made_safe() {
        assert_eq!(clean_name("My: Mod/2"), "My Mod 2");
        assert_eq!(clean_name(".hidden"), "hidden");
        assert_eq!(clean_name("CON"), "Mod CON");
        assert_eq!(clean_name("2-in-1 Pack"), "2-in-1 Pack");
        assert!(safe_rel("../x").is_none());
        assert!(safe_rel("a/b:stream").is_none());
        assert!(safe_rel("C:/x").is_none());
        assert!(safe_rel("nul.txt").is_none());
        assert_eq!(safe_rel("a\\b").unwrap(), PathBuf::from("a").join("b"));
        // names compared ignoring case, about as NTFS compares them
        assert_eq!(fold("RomFS/Data"), fold("romfs/dATA"));
        assert_eq!(fold("\u{3c2}"), fold("\u{3c3}"));
        assert_ne!(fold("\u{df}"), fold("\u{1e9e}"));
    }

    #[test]
    fn pack_with_two_mods_installs_both_and_keeps_mod_ini() {
        let g = tmp("pack");
        let mods = g.join("mods");
        let arc = g.join("Pack.zip");
        zip_of(&arc, &[("Pack/A/RomFS/data/x.bin", b"1"), ("Pack/A/mod.json", br#"{"name":"Alpha"}"#), ("Pack/B/exefs/p.pchtxt", b"@nsobid 00")]);
        let pv = inspect(&mods, &arc).unwrap();
        assert_eq!(pv.candidates.len(), 2);
        assert_eq!(pv.candidates[0].name, "Alpha");
        assert_eq!(pv.candidates[1].name, "B");
        // an installed Alpha with a part switched off: replacing it keeps that
        fs::create_dir_all(mods.join("Alpha/romfs")).unwrap();
        fs::write(mods.join("Alpha/mod.ini"), "romfs = off\n").unwrap();
        let picks: Vec<Pick> = pv.candidates.iter().map(|c| Pick { rel: c.rel.clone(), name: c.name.clone(), replace: true }).collect();
        let r = install(&mods, &pv.session, &picks).unwrap();
        assert_eq!(r.names, vec!["Alpha", "B"]);
        assert!(r.needs_setup);
        assert!(mods.join("Alpha/romfs/data/x.bin").is_file());
        assert!(fs::read_to_string(mods.join("Alpha/mod.ini")).unwrap().contains("romfs = off"));
        assert!(mods.join("B/exefs/p.pchtxt").is_file());
        // the staging folder is gone
        assert!(fs::read_dir(&mods).unwrap().flatten().all(|e| !e.file_name().to_string_lossy().starts_with('.')));
        let _ = fs::remove_dir_all(&g);
    }

    #[test]
    fn a_mods_other_folders_and_files_are_kept() {
        let g = tmp("keep");
        let mods = g.join("mods");
        let arc = g.join("Chars.zip");
        zip_of(
            &arc,
            &[
                ("Chars/romfs/data/x.bin", b"1"),
                ("Chars/exefs/loader.dll", b"d"),
                ("Chars/charloader/delta.jsonl", b"{}"),
                ("Chars/charloader/data/t.bin", b"2"),
                ("Chars/emblemweave.json", b"{}"),
                ("Chars/LICENSE", b"gpl"),
                ("Chars/README.md", b"hi"),
                ("Chars/source/gen.py", b"print()"),
                ("Chars/.git/config", b"x"),
                ("Chars/__MACOSX/Chars/._x", b"x"),
                ("Chars/charloader/.cache/c.bin", b"x"),
                ("Chars/charloader/__MACOSX/m.bin", b"x"),
                ("Chars/charloader/._t.bin", b"x"),
                ("Chars/romfs/.keep", b"romfs keeps its dotfiles, as before"),
            ],
        );
        let pv = inspect(&mods, &arc).unwrap();
        assert_eq!(pv.candidates.len(), 1);
        let picks = vec![Pick { rel: pv.candidates[0].rel.clone(), name: "Chars".into(), replace: true }];
        install(&mods, &pv.session, &picks).unwrap();
        let m = mods.join("Chars");
        for f in ["romfs/data/x.bin", "exefs/loader.dll", "charloader/delta.jsonl", "charloader/data/t.bin", "emblemweave.json", "LICENSE", "readme.md", "source/gen.py"] {
            assert!(m.join(f).is_file(), "{f} kept");
        }
        // the names as written (README.md is installed as readme.md, as before), on any file system
        assert_eq!(names_in(&m), vec!["LICENSE", "charloader", "emblemweave.json", "exefs", "readme.md", "romfs", "source"]);
        for f in [".git", "__MACOSX", "charloader/.cache", "charloader/__MACOSX", "charloader/._t.bin"] {
            assert!(!m.join(f).exists(), "{f} left out");
        }
        assert!(m.join("romfs/.keep").is_file());
        let _ = fs::remove_dir_all(&g);
    }

    #[test]
    fn a_mod_is_replaced_only_when_the_player_says_so_and_the_old_one_is_kept() {
        let g = tmp("replace");
        let mods = g.join("mods-131072");
        let src = g.join("src");
        fs::create_dir_all(src.join("romfs")).unwrap();
        fs::write(src.join("romfs/new.bin"), b"new").unwrap();
        for old in ["03-Other", "_Off", "Exact"] {
            fs::create_dir_all(mods.join(old).join("romfs/sub")).unwrap();
            fs::write(mods.join(old).join("romfs/sub/old.bin"), old).unwrap();
        }
        let pick = |name: &str, replace| [Pick { rel: String::new(), name: name.into(), replace }];
        let go = |name: &str, replace| install(&mods, &inspect(&mods, &src).unwrap().session, &pick(name, replace));
        // a name typed over the suggested one that is another mod's: refused, and nothing changed
        for (typed, folder) in [("Other", "03-Other"), ("other", "03-Other"), ("03-Other", "03-Other"), ("Off", "_Off"), ("exact", "Exact")] {
            assert_eq!(install_replaces(&mods, &pick(typed, false)), vec![Some(folder.to_string())], "{typed}");
            let e = go(typed, false).unwrap_err();
            assert!(e.contains(folder), "{e}");
        }
        assert_eq!(names_in(&mods).iter().filter(|n| !n.starts_with('.')).count(), 3);
        assert!(mods.join("03-Other/romfs/sub/old.bin").is_file());
        // a number of its own makes it another mod
        assert_eq!(install_replaces(&mods, &[pick("New", false), pick("a/b", false), pick("32-Other", false)].concat()), vec![None, None, None]);
        assert!(!go("New", false).unwrap().replaced);
        // confirmed: it takes the folder's place in the order, and the old one is in mods-removed, twice when done twice
        for n in 1..=2 {
            let r = go("Other", true).unwrap();
            assert_eq!((r.names, r.replaced, r.note), (vec!["03-Other".to_string()], true, None));
            assert_eq!(names_in(&mods.join("03-Other/romfs")), vec!["new.bin"]);
            assert_eq!(names_in(&g.join("mods-removed")).len(), n);
        }
        let kept = names_in(&g.join("mods-removed")).into_iter().map(|n| g.join("mods-removed").join(n)).collect::<Vec<_>>();
        assert!(kept.iter().all(|k| k.file_name().unwrap().to_string_lossy().starts_with("03-Other-")));
        assert_eq!(kept.iter().filter(|k| fs::read_to_string(k.join("romfs/sub/old.bin")).is_ok_and(|t| t == "03-Other")).count(), 1);
        // two picks for one installed mod
        let two = [pick("Other", true), pick("03-Other", true)].concat();
        assert!(install(&mods, &inspect(&mods, &src).unwrap().session, &two).unwrap_err().contains("both be named"));
        let _ = fs::remove_dir_all(&g);
    }

    #[test]
    fn a_replaced_mod_that_cannot_be_moved_away_is_not_deleted() {
        let g = tmp("removed");
        let mods = g.join("mods");
        let src = g.join("src");
        fs::create_dir_all(src.join("romfs")).unwrap();
        fs::create_dir_all(mods.join("A/romfs")).unwrap();
        fs::write(mods.join("A/romfs/old.bin"), b"old").unwrap();
        fs::write(g.join("mods-removed"), b"a file is in the way").unwrap();
        let r = install(&mods, &inspect(&mods, &src).unwrap().session, &[Pick { rel: String::new(), name: "A".into(), replace: true }]).unwrap();
        assert!(r.note.unwrap().contains("mods-removed"));
        let left = names_in(&mods).into_iter().find(|n| n.starts_with(".oc-install-kept-")).unwrap();
        assert!(mods.join(left).join("romfs/old.bin").is_file());
        // renamed or deleted since, the new one does not bring the old one back
        fs::rename(mods.join("A"), mods.join("01-A")).unwrap();
        clean_stale(&mods);
        assert_eq!(mods_in(&mods), vec!["01-A"]);
        fs::rename(mods.join("01-A"), mods.join("A")).unwrap();
        // the next install moves it there once it can
        fs::remove_file(g.join("mods-removed")).unwrap();
        clean_stale(&mods);
        assert_eq!(names_in(&mods), vec!["A"]);
        assert!(g.join("mods-removed").join(&names_in(&g.join("mods-removed"))[0]).join("romfs/old.bin").is_file());
        // a copy, as to another drive
        copy_all(&g.join("mods-removed"), &g.join("copy")).unwrap();
        assert!(g.join("copy").join(&names_in(&g.join("copy"))[0]).join("romfs/old.bin").is_file());
        let _ = fs::remove_dir_all(&g);
    }

    fn install_folder(mods: &Path, src: &Path, name: &str) -> Result<Installed, String> {
        let pv = inspect(mods, src)?;
        install(mods, &pv.session, &[Pick { rel: pv.candidates[0].rel.clone(), name: name.into(), replace: true }])
    }

    fn names_in(d: &Path) -> Vec<String> {
        let mut v: Vec<String> = fs::read_dir(d).unwrap().flatten().map(|e| e.file_name().to_string_lossy().into_owned()).collect();
        v.sort();
        v
    }

    #[test]
    fn a_dlc_mod_installs_under_its_data_id_folder() {
        let g = tmp("dlc");
        let mods = g.join("mods");
        let src = g.join("src");
        let dlc = format!("{:016x}", crate::setup::PROGRAM_ID + 0x1001);   // lower case in the source
        let other = "0100000000010000";                                      // another title: skipped
        fs::create_dir_all(src.join(&dlc).join("Outfit/romfs/Data")).unwrap();
        fs::write(src.join(&dlc).join("Outfit/romfs/Data/a.bin"), b"1").unwrap();
        fs::create_dir_all(src.join(other).join("Else/romfs")).unwrap();
        fs::write(src.join(other).join("Else/romfs/b.bin"), b"2").unwrap();
        let pv = inspect(&mods, &src).unwrap();
        assert_eq!(pv.candidates.len(), 1, "only the DLC's mod is offered");
        let r = install(&mods, &pv.session, &[Pick { rel: pv.candidates[0].rel.clone(), name: "Outfit".into(), replace: true }]).unwrap();
        assert!(!r.needs_setup);
        assert!(mods.join(dlc.to_ascii_uppercase()).join("Outfit/romfs/Data/a.bin").is_file());
        assert!(!mods.join("Outfit").exists(), "not at the top of mods/");
        // installing it again finds it there, also when switched off by name
        let pv = inspect(&mods, &src).unwrap();
        assert!(pv.candidates[0].exists);
        let up = mods.join(dlc.to_ascii_uppercase());
        fs::rename(up.join("Outfit"), up.join("-Outfit")).unwrap();
        let pv = inspect(&mods, &src).unwrap();
        assert!(pv.candidates[0].exists);
        assert_eq!(pv.candidates[0].name, "-Outfit");
        // a launcher that closed half way left a replaced copy in the DLC folder: it gets its name back
        fs::rename(up.join("-Outfit"), up.join(format!("{STAGE_PREFIX}old-1-2-Outfit"))).unwrap();
        let _ = inspect(&mods, &src).unwrap();
        assert!(up.join("Outfit").is_dir());
        let _ = fs::remove_dir_all(&g);
    }

    #[test]
    fn romfslite_and_romfs_ext_install_as_data_parts() {
        let g = tmp("lite");
        let mods = g.join("mods");
        let src = g.join("src");
        fs::create_dir_all(src.join("RomfsLite/Data")).unwrap();
        fs::write(src.join("RomfsLite/Data/.hidden.bin"), b"1").unwrap();
        fs::create_dir_all(src.join("romfs_ext/Data")).unwrap();
        fs::write(src.join("romfs_ext/Data/a.bin.stub"), b"").unwrap();
        install_folder(&mods, &src, "L").unwrap();
        assert_eq!(names_in(&mods.join("L")), vec!["romfs_ext", "romfslite"]);
        assert!(mods.join("L/romfslite/Data/.hidden.bin").is_file(), "a data part keeps every file, as romfs/ does");
        let _ = fs::remove_dir_all(&g);
    }

    #[test]
    fn the_launchers_own_names_are_files_or_the_install_fails_cleanly() {
        let g = tmp("meta");
        let mods = g.join("mods");
        for bad in ["source.json", "mod.ini", "mod.json", "thumb.png"] {
            let src = g.join(format!("src-{bad}"));
            fs::create_dir_all(src.join("romfs")).unwrap();
            fs::create_dir_all(src.join(bad)).unwrap();
            let e = install_folder(&mods, &src, "M").unwrap_err();
            assert!(e.contains("not a file"), "{bad}: {e}");
            assert!(names_in(&mods).is_empty(), "nothing installed or left over for {bad}");
        }
        // the launcher's temporary file is not copied, whatever it is
        let src = g.join("tmpnames");
        fs::create_dir_all(src.join("romfs")).unwrap();
        fs::create_dir_all(src.join("mod.ini.tmp")).unwrap();
        fs::write(src.join("Mod.JSON"), "{}").unwrap();
        install_folder(&mods, &src, "M").unwrap();
        assert_eq!(names_in(&mods.join("M")), vec!["mod.json", "romfs"]);
        let _ = fs::remove_dir_all(&g);
    }

    #[test]
    fn a_browse_download_gets_its_metadata_before_the_swap_and_reinstall_keeps_mod_ini() {
        let g = tmp("remote");
        let mods = g.join("mods");
        let remote = |dl: &Path| Remote { name: "Mm".into(), version: None, author: None, description: None, source: serde_json::json!({"id": 7}), thumb: None, download_dir: dl.to_path_buf() };
        let go = |tag: &str, files: &[(&str, &[u8])]| {
            let dl = g.join(tag);
            fs::create_dir_all(&dl).unwrap();
            let arc = dl.join("m.zip");
            zip_of(&arc, files);
            let pv = inspect_remote(&mods, &arc, remote(&dl)).unwrap();
            install(&mods, &pv.session, &[Pick { rel: pv.candidates[0].rel.clone(), name: "Mm".into(), replace: true }]).unwrap();
        };
        go("dl", &[("M/romfs/a.bin", b"1"), ("M/settings.ini", b"shipped"), ("M/old.txt", b"stale")]);
        assert!(fs::read_to_string(mods.join("Mm/source.json")).unwrap().contains('7'));
        assert!(mods.join("Mm/mod.json").is_file());
        // reinstall: the player's mod.ini stays; files of the old install are gone and an edited settings.ini is replaced
        fs::write(mods.join("Mm/mod.ini"), "romfs = off\n").unwrap();
        fs::write(mods.join("Mm/settings.ini"), "edited").unwrap();
        fs::write(mods.join("Mm/runtime.dat"), "x").unwrap();
        go("dl2", &[("M/romfs/a.bin", b"2"), ("M/settings.ini", b"shipped")]);
        assert!(fs::read_to_string(mods.join("Mm/mod.ini")).unwrap().contains("romfs = off"));
        assert_eq!(fs::read_to_string(mods.join("Mm/settings.ini")).unwrap(), "shipped");
        assert!(!mods.join("Mm/runtime.dat").exists() && !mods.join("Mm/old.txt").exists());
        // a new version that ships its own mod.ini: its patch_rules line comes in, the player's romfs = off stays
        go("dl3", &[("M/romfs/a.bin", b"3"), ("M/mod.ini", b"romfs = on\npatch_rules = recomp\n")]);
        let ini = fs::read_to_string(mods.join("Mm/mod.ini")).unwrap();
        assert!(ini.contains("romfs = off") && !ini.contains("romfs = on") && ini.contains("patch_rules = recomp"), "{ini}");
        // the next version's mod.ini has no patch_rules: the line the mod had stays
        go("dl4", &[("M/romfs/a.bin", b"4"), ("M/mod.ini", b"; settings\n")]);
        let ini = fs::read_to_string(mods.join("Mm/mod.ini")).unwrap();
        assert!(ini.contains("romfs = off") && ini.contains("patch_rules = recomp") && ini.contains("; settings"), "{ini}");
        let _ = fs::remove_dir_all(&g);
    }

    /// A .zip or (by the extension) a solid .7z of these files, in this order.
    fn arc_of(path: &Path, files: &[(&str, &[u8])]) {
        if path.extension().is_some_and(|e| e == "7z") {
            let mut w = sevenz_rust2::ArchiveWriter::create(path).unwrap();
            let entries = files.iter().map(|(n, _)| sevenz_rust2::ArchiveEntry::new_file(n)).collect();
            let readers = files.iter().map(|(_, b)| sevenz_rust2::SourceReader::new(*b)).collect();
            w.push_archive_entries(entries, readers).unwrap();
            w.finish().unwrap();
        } else {
            zip_of(path, files);
        }
    }

    fn pick_all(pv: &Preview) -> Vec<Pick> {
        pv.candidates.iter().map(|c| Pick { rel: c.rel.clone(), name: c.name.clone(), replace: true }).collect()
    }

    /// The installed mods (hidden staging folders left out).
    fn mods_in(d: &Path) -> Vec<String> {
        names_in(d).into_iter().filter(|n| !n.starts_with('.')).collect()
    }

    #[test]
    fn folder_spellings_merge_and_only_real_clashes_in_a_picked_mod_are_refused() {
        let g = tmp("case");
        let mods = g.join("mods");
        for ext in ["zip", "7z"] {
            let arc = g.join(format!("c.{ext}"));
            let inspect_of = |files: &[(&str, &[u8])]| {
                let _ = fs::remove_dir_all(&mods);
                arc_of(&arc, files);
                inspect(&mods, &arc).unwrap()
            };
            // folders spelt in two cases are one folder (spelt as first seen), as Windows always unpacked them
            let pv = inspect_of(&[("MyMod/romfs/a.bin", b"1"), ("mymod/exefs/b.ips", b"2")]);
            assert_eq!(pv.candidates.len(), 1, "{ext}");
            install(&mods, &pv.session, &pick_all(&pv)).unwrap();
            assert_eq!(names_in(&mods.join("MyMod")), vec!["exefs", "romfs"], "{ext}");
            assert!(mods.join("MyMod/romfs/a.bin").is_file() && mods.join("MyMod/exefs/b.ips").is_file());

            let pv = inspect_of(&[("A/romfs/Data/x", b"1"), ("A/romfs/data/y", b"2")]);
            install(&mods, &pv.session, &pick_all(&pv)).unwrap();
            assert_eq!(names_in(&mods.join("A/romfs")), vec!["Data"], "{ext}");
            assert_eq!(names_in(&mods.join("A/romfs/Data")), vec!["x", "y"], "{ext}");

            let pv = inspect_of(&[("A/Variant/romfs/x", b"1"), ("A/variant/ROMFS/y", b"2")]);
            assert_eq!(pv.candidates.iter().map(|c| c.rel.as_str()).collect::<Vec<_>>(), vec!["A/Variant"], "{ext}");
            install(&mods, &pv.session, &pick_all(&pv)).unwrap();
            assert_eq!(names_in(&mods.join("Variant")), vec!["romfs"], "{ext}");
            assert_eq!(names_in(&mods.join("Variant/romfs")), vec!["x", "y"], "{ext}");

            // two files, or a file and a folder, at one path ignoring case: the mod is listed, its install refused, nothing installed
            for files in [
                vec![("A/romfs/x.bin", &b"1"[..]), ("A/readme.md", b"1"), ("A/README.MD", b"2")],
                vec![("A/romfs/x.bin", b"1"), ("A/ROMFS/X.BIN", b"2")],
                vec![("A/romfs/x.bin", b"1"), ("A/data", b"file"), ("A/Data/f.txt", b"2")],
                vec![("A/romfs/x.bin", b"1"), ("A/Data/f.txt", b"2"), ("A/data", b"file")],
                vec![("A/romfs/sub/x.bin", b"1"), ("a/RomFS/Sub/x.bin", b"2")],
            ] {
                let pv = inspect_of(&files);
                assert_eq!(pv.candidates.len(), 1, "{ext} {files:?}");
                let e = install(&mods, &pv.session, &pick_all(&pv)).unwrap_err();
                assert!(e.contains("the same path, ignoring case"), "{ext}: {e}");
                assert!(mods_in(&mods).is_empty(), "{ext}: nothing installed for {files:?}");
                cancel(&pv.session);
                assert!(names_in(&mods).is_empty(), "{ext}: no staging folder left");
            }

            // a clash in a mod not picked, outside any mod, or in what a mod leaves out (hidden, __MACOSX) does not matter; the clashing
            // entries come first, so the .7z decoder has data left unread before the files that are unpacked
            let pv = inspect_of(&[
                ("B/readme.md", b"1"),
                ("B/README.md", b"2"),
                ("readme.txt", b"1"),
                ("README.TXT", b"2"),
                ("A/__MACOSX/m", b"1"),
                ("A/__MACOSX/M", b"2"),
                ("A/.cache", b"1"),
                ("A/.CACHE", b"2"),
                ("A/romfs/x.bin", b"a-data"),
                ("B/romfs/y.bin", b"b-data"),
            ]);
            assert_eq!(pv.candidates.iter().map(|c| c.rel.as_str()).collect::<Vec<_>>(), vec!["A", "B"], "{ext}");
            let picks = pick_all(&pv);
            let e = install(&mods, &pv.session, &picks).unwrap_err();
            assert!(e.starts_with("B: ") && e.contains("the same path, ignoring case"), "{ext}: {e}");
            assert!(mods_in(&mods).is_empty(), "{ext}: nothing installed when B is picked too");
            install(&mods, &pv.session, &picks[..1]).unwrap();
            assert_eq!(fs::read(mods.join("A/romfs/x.bin")).unwrap(), b"a-data", "{ext}");
            assert_eq!(names_in(&mods.join("A")), vec!["romfs"], "{ext}");
        }
        // companion files keep being installed in lower case, as the Windows lookup did
        let arc = g.join("c.zip");
        let _ = fs::remove_dir_all(&mods);
        zip_of(&arc, &[("A/romfs/x.bin", b"1"), ("A/README.MD", b"r"), ("A/Mod.JSON", b"{}"), ("A/Thumb.PNG", b"p"), ("A/License", b"l")]);
        let pv = inspect(&mods, &arc).unwrap();
        install(&mods, &pv.session, &[Pick { rel: pv.candidates[0].rel.clone(), name: "A".into(), replace: true }]).unwrap();
        assert_eq!(names_in(&mods.join("A")), vec!["License", "mod.json", "readme.md", "romfs", "thumb.png"]);
        let _ = fs::remove_dir_all(&g);
    }

    /// Whether `d` tells names apart by case (Linux; a folder made case-sensitive on Windows).
    fn case_sensitive(d: &Path) -> bool {
        fs::write(d.join("probe"), "").unwrap();
        let cs = !d.join("PROBE").exists();
        fs::remove_file(d.join("probe")).unwrap();
        cs
    }

    #[test]
    fn a_local_folder_with_two_spellings_installs_as_on_windows() {
        let g = tmp("csfs");
        if !case_sensitive(&g) {
            eprintln!("a_local_folder_with_two_spellings_installs_as_on_windows: {} is not case-sensitive, nothing to test", g.display());
            let _ = fs::remove_dir_all(&g);
            return;
        }
        let mods = g.join("mods");
        let src = g.join("s");
        for (f, b) in [("romfs/Data/x", "1"), ("RomFS/data/y", "2"), ("ROMFS/z", "3"), ("Docs/a.txt", "a"), ("docs/b.txt", "b"), ("ExeFS/p.ips", "p"), ("README.md", "r")] {
            fs::create_dir_all(src.join(f).parent().unwrap()).unwrap();
            fs::write(src.join(f), b).unwrap();
        }
        let r = install_folder(&mods, &src, "M").unwrap();
        assert!(r.needs_setup);
        let m = mods.join("M");
        // merged into one folder each; romfs/exefs and readme in lower case, other folders spelt as the first by name ("D" < "d")
        assert_eq!(names_in(&m), vec!["Docs", "exefs", "readme.md", "romfs"]);
        assert_eq!(names_in(&m.join("romfs")), vec!["Data", "z"]);
        assert_eq!(names_in(&m.join("romfs/Data")), vec!["x", "y"]);
        assert_eq!(names_in(&m.join("Docs")), vec!["a.txt", "b.txt"]);
        // real clashes are refused, whichever the file system lists first
        for (f, g2) in [("romfs/a.bin", "RomFS/A.BIN"), ("readme.md", "README.md"), ("data", "Data/x"), ("Data/x", "data")] {
            let s2 = g.join("clash");
            let _ = fs::remove_dir_all(&s2);
            for p in [f, g2] {
                fs::create_dir_all(s2.join(p).parent().unwrap()).unwrap();
                fs::write(s2.join(p), "x").unwrap();
            }
            fs::create_dir_all(s2.join("romfs")).unwrap();
            let e = install_folder(&mods, &s2, "C").unwrap_err();
            assert!(e.contains("the same path, ignoring case"), "{f} + {g2}: {e}");
            assert!(!mods.join("C").exists());
        }
        // an archive unpacked here holds one spelling per folder, as on Windows
        let arc = g.join("a.zip");
        zip_of(&arc, &[("A/Data/x", b"1"), ("a/data/y", b"2"), ("A/romfs/q", b"3")]);
        let pv = inspect(&mods, &arc).unwrap();
        let root = with_sessions(|s| s[&pv.session].root.clone());
        assert_eq!(names_in(&root), vec!["A"]);
        assert_eq!(names_in(&root.join("A")), vec!["Data", "romfs"]);
        cancel(&pv.session);
        let _ = fs::remove_dir_all(&g);
    }

    #[test]
    fn a_folder_inside_a_mod_that_holds_romfs_is_copied_and_also_offered_on_its_own() {
        let g = tmp("variant");
        let mods = g.join("mods");
        let src = g.join("s");
        for (f, n) in [
            ("romfs/x.bin", 1),
            ("Optional/romfs/y.bin", 5000),
            ("Optional/readme.txt", 1),
            ("extras/Variant/exefs/p.ips", 1),
            ("extras/Variant/data.bin", 1),
            ("extras/keep.txt", 1),
            ("extras/deeper/a/b/RomFS/c.bin", 1),
            ("data/romfs", 1), // a file named romfs does not make a mod
        ] {
            fs::create_dir_all(src.join(f).parent().unwrap()).unwrap();
            fs::write(src.join(f), vec![0u8; n]).unwrap();
        }
        // a code mod's own data folder can look like a variant (a DLL reading charloader/romfs/): nothing is dropped; folders holding
        // romfs or exefs are counted apart from the other extras (a variant can be as big as a texture pack)
        let p = plan(&src, "", &Clashes::new());
        assert_eq!((p.extra_files, p.extra_bytes, p.patches), (2, 2, 0));
        assert_eq!((p.variant_files, p.variant_bytes), (5, 5004));
        assert!(p.check(2, 2).is_ok(), "variants are not in the extras budget");
        let pv = inspect(&mods, &src).unwrap();
        let listed: Vec<_> = pv.candidates.iter().map(|c| (c.rel.as_str(), c.inside)).collect();
        assert_eq!(listed, vec![("", None), ("Optional", Some(0)), ("extras/Variant", Some(0)), ("extras/deeper/a/b", Some(0))]);
        assert_eq!((pv.candidates[0].files, pv.candidates[0].patches), (8, 0));
        assert_eq!((pv.candidates[2].files, pv.candidates[2].patches), (2, 1), "its own exefs counts when it is the mod");
        install(&mods, &pv.session, &[Pick { rel: String::new(), name: "V".into(), replace: true }]).unwrap();
        let m = mods.join("V");
        assert_eq!(names_in(&m), vec!["Optional", "data", "extras", "romfs"]);
        assert!(m.join("Optional/romfs/y.bin").is_file() && m.join("extras/Variant/exefs/p.ips").is_file());
        assert!(m.join("extras/deeper/a/b/RomFS/c.bin").is_file() && m.join("data/romfs").is_file());
        assert_eq!(mods_in(&mods), vec!["V"]);
        // picked, a variant installs as a mod of its own, named after the outer one even when it has the outer one's mod.json: it
        // never replaces the outer mod
        fs::write(src.join("mod.json"), br#"{"name":"Pack"}"#).unwrap();
        fs::write(src.join("Optional/mod.json"), br#"{"name":"Pack"}"#).unwrap();
        let pv = inspect(&mods, &src).unwrap();
        assert_eq!(pv.candidates[1].name, "Pack - Optional");
        assert!(!pv.candidates[1].exists);
        install(&mods, &pv.session, &[Pick { rel: "Optional".into(), name: pv.candidates[1].name.clone(), replace: true }]).unwrap();
        assert_eq!(names_in(&mods.join("Pack - Optional")), vec!["mod.json", "readme.txt", "romfs"]);
        assert_eq!(mods_in(&mods), vec!["Pack - Optional", "V"]);
        assert!(mods.join("V/romfs/x.bin").is_file());
        let _ = fs::remove_dir_all(&g);
    }

    #[test]
    fn a_mod_whose_romfs_clashes_is_listed_and_refused_with_the_reason() {
        let g = tmp("clashmod");
        let mods = g.join("mods");
        for ext in ["zip", "7z"] {
            let arc = g.join(format!("c.{ext}"));
            let _ = fs::remove_dir_all(&mods);
            // a file ROMFS first: the folder romfs/ clashes with it and is not unpacked, so B holds no romfs/ in the staging folder
            arc_of(&arc, &[("A/romfs/a.bin", b"1"), ("B/ROMFS", b"2"), ("B/romfs/b.bin", b"3")]);
            let pv = inspect(&mods, &arc).unwrap();
            assert_eq!(pv.candidates.iter().map(|c| c.rel.as_str()).collect::<Vec<_>>(), vec!["A", "B"], "{ext}");
            let e = install(&mods, &pv.session, &[Pick { rel: "B".into(), name: "B".into(), replace: true }]).unwrap_err();
            assert!(e.contains("same path, ignoring case"), "{ext}: {e}");
            let pv = inspect(&mods, &arc).unwrap();
            install(&mods, &pv.session, &[Pick { rel: "A".into(), name: "A".into(), replace: true }]).unwrap();
            assert_eq!(mods_in(&mods), vec!["A"], "{ext}");
        }
        let _ = fs::remove_dir_all(&g);
    }

    #[test]
    fn needs_setup_and_the_preview_count_what_is_installed() {
        let g = tmp("setup");
        let mods = g.join("mods");
        let src = g.join("s");
        for (f, n) in [("romfs/p.pchtxt", 1), ("source/notes.ips", 1), ("source/tool.dll", 1), (".git/big.ips", 1000), ("__MACOSX/m", 1000)] {
            fs::create_dir_all(src.join(f).parent().unwrap()).unwrap();
            fs::write(src.join(f), vec![0u8; n]).unwrap();
        }
        let pv = inspect(&mods, &src).unwrap();
        let c = &pv.candidates[0];
        assert_eq!((c.files, c.bytes, c.patches, c.dlls), (3, 3, 0, 0), "only what is installed, patches and DLLs in exefs only");
        cancel(&pv.session);
        assert!(!install_folder(&mods, &src, "A").unwrap().needs_setup);
        fs::create_dir_all(src.join("exefs/sub")).unwrap();
        fs::write(src.join("exefs/p.pchtxt"), "x").unwrap();
        fs::write(src.join("exefs/sub/hook.dll"), "x").unwrap();
        let pv = inspect(&mods, &src).unwrap();
        let c = &pv.candidates[0];
        assert_eq!((c.files, c.patches, c.dlls), (5, 1, 1));
        cancel(&pv.session);
        assert!(install_folder(&mods, &src, "B").unwrap().needs_setup);
        let _ = fs::remove_dir_all(&g);
    }

    #[test]
    fn extra_content_has_a_budget_checked_before_the_first_mod_is_installed() {
        let g = tmp("budget");
        let mods = g.join("mods");
        let src = g.join("s");
        fs::create_dir_all(src.join("romfs")).unwrap();
        fs::create_dir_all(src.join("data")).unwrap();
        fs::write(src.join("data/a.bin"), vec![0u8; 3000]).unwrap();
        fs::write(src.join("data/b.bin"), vec![0u8; 3000]).unwrap();
        fs::write(src.join("data/.hidden"), vec![0u8; 9000]).unwrap();
        let p = plan(&src, "", &Clashes::new());
        assert_eq!((p.extra_files, p.extra_bytes), (2, 6000), "hidden files are not counted");
        assert!(p.check(10, 6000).is_ok() && p.check(1, 6000).is_err() && p.check(10, 5999).is_err());
        // the real file budget, for a pick that comes after another
        let pack = g.join("pack");
        fs::create_dir_all(pack.join("Big/romfs")).unwrap();
        fs::create_dir_all(pack.join("Big/many")).unwrap();
        for i in 0..=EXTRA_MAX_FILES {
            fs::write(pack.join("Big/many").join(i.to_string()), b"").unwrap();
        }
        fs::create_dir_all(pack.join("Small/romfs")).unwrap();
        let pv = inspect(&mods, &pack).unwrap();
        let picks: Vec<Pick> = pv.candidates.iter().map(|c| Pick { rel: c.rel.clone(), name: c.name.clone(), replace: true }).collect();
        assert_eq!(picks.len(), 2);
        let e = install(&mods, &pv.session, &picks).unwrap_err();
        assert!(e.contains("Big") && e.contains("not installed"), "{e}");
        assert!(!mods.join("Small").exists() && !mods.join("Big").exists(), "nothing was installed");
        cancel(&pv.session);
        let _ = fs::remove_dir_all(&g);
    }

    #[cfg(windows)]
    #[test]
    fn windows_hidden_entries_are_left_out_at_every_depth() {
        let g = tmp("hidden");
        let mods = g.join("mods");
        let src = g.join("s");
        fs::create_dir_all(src.join("romfs")).unwrap();
        fs::create_dir_all(src.join("data/sub")).unwrap();
        for f in ["desktop.ini", "data/Thumbs.db", "data/sub/ok.bin", "mod.json", "Thumb.png", "README.md", "data/mod.json"] {
            fs::write(src.join(f), "x").unwrap();
        }
        fs::write(src.join("romfs/a.bin"), "x").unwrap();
        for f in ["desktop.ini", "data/Thumbs.db", "mod.json", "Thumb.png", "README.md", "data/mod.json", "romfs"] {
            assert!(std::process::Command::new("attrib").arg("+h").arg(src.join(f)).status().unwrap().success());
        }
        install_folder(&mods, &src, "H").unwrap();
        // romfs/ and the files the launcher or the player reads at the mod's top are kept whatever their attribute, as before
        assert_eq!(names_in(&mods.join("H")), vec!["data", "mod.json", "readme.md", "romfs", "thumb.png"]);
        assert_eq!(names_in(&mods.join("H/data")), vec!["sub"]);
        assert!(mods.join("H/data/sub/ok.bin").is_file() && mods.join("H/romfs/a.bin").is_file());
        let _ = fs::remove_dir_all(&g);
    }

    #[test]
    fn device_names_unicode_and_long_paths() {
        for bad in ["COM\u{b9}", "lpt\u{b3}.txt", "a/COM\u{b2}", "COM1", "aux.txt"] {
            assert!(safe_rel(bad).is_none(), "{bad}");
        }
        assert_eq!(clean_name("COM\u{b9}"), "Mod COM\u{b9}");
        assert!(safe_rel("\u{65e5}\u{672c}\u{8a9e}/\u{30d5}\u{30a1}\u{30a4}\u{30eb}.txt").is_some());
        assert!(safe_rel("COM\u{e9}").is_some() && safe_rel("COM12").is_some());
        assert!(safe_rel(&"a".repeat(255)).is_some() && safe_rel(&"a".repeat(256)).is_none());
        // an extra folder with a Unicode name and a path longer than Windows' MAX_PATH (260) arrives whole, from a folder and from an
        // archive (std adds the \\?\ prefix to long paths on Windows)
        let g = tmp("uni");
        let mods = g.join("mods");
        let src = g.join("s");
        let rel: PathBuf = ["\u{30c7}\u{30fc}\u{30bf}", &"d".repeat(80), &"e".repeat(80), &"f".repeat(80), "\u{65e5}\u{672c}.bin"].iter().collect();
        let deep = src.join(&rel);
        fs::create_dir_all(deep.parent().unwrap()).unwrap();
        fs::write(&deep, "x").unwrap();
        fs::create_dir_all(src.join("romfs")).unwrap();
        install_folder(&mods, &src, "U").unwrap();
        let got = mods.join("U").join(&rel);
        assert!(got.to_string_lossy().chars().count() > 260 && deep.to_string_lossy().chars().count() > 260, "{}", got.display());
        assert!(got.is_file());
        let arc = g.join("long.zip");
        let name = format!("L/romfs/{}", rel.to_string_lossy().replace('\\', "/"));
        zip_of(&arc, &[(&name, b"y")]);
        let pv = inspect(&mods, &arc).unwrap();
        install(&mods, &pv.session, &pick_all(&pv)).unwrap();
        assert_eq!(fs::read(mods.join("L/romfs").join(&rel)).unwrap(), b"y");
        let _ = fs::remove_dir_all(&g);
    }

    #[test]
    fn a_mod_with_only_romfs_and_exefs_installs_as_before() {
        let g = tmp("plain");
        let mods = g.join("mods");
        let arc = g.join("Plain.zip");
        zip_of(&arc, &[("RomFS/a/b.bin", b"1"), ("ExeFS/p.pchtxt", b"@nsobid 00"), ("mod.json", br#"{"name":"Plain"}"#), ("thumb.png", b"p")]);
        let pv = inspect(&mods, &arc).unwrap();
        install(&mods, &pv.session, &[Pick { rel: String::new(), name: pv.candidates[0].name.clone(), replace: true }]).unwrap();
        let mut seen: Vec<String> = fs::read_dir(mods.join("Plain")).unwrap().flatten().map(|e| e.file_name().to_string_lossy().into_owned()).collect();
        seen.sort();
        assert_eq!(seen, vec!["exefs", "mod.json", "romfs", "thumb.png"]);
        let _ = fs::remove_dir_all(&g);
    }

    #[test]
    fn unsafe_and_empty_archives_are_refused() {
        let g = tmp("bad");
        let mods = g.join("mods");
        let arc = g.join("bad.zip");
        zip_of(&arc, &[("x/romfs/a:b", b"1")]);
        assert!(inspect(&mods, &arc).is_err());
        zip_of(&arc, &[("readme.txt", b"hello")]);
        assert!(matches!(inspect(&mods, &arc), Err(e) if e.contains("No mod found")));
        assert!(fs::read_dir(&mods).unwrap().flatten().next().is_none(), "no staging folder left");
        let _ = fs::remove_dir_all(&g);
    }

    #[test]
    fn a_title_id_folder_takes_the_archive_name() {
        let g = tmp("tid");
        let mods = g.join("mods");
        let arc = g.join("Cool Mod.zip");
        zip_of(&arc, &[("atmosphere/contents/04007EF01F8AE000/romfs/x.bin", b"1"), ("atmosphere/contents/0100000000000000/romfs/y.bin", b"1")]);
        let pv = inspect(&mods, &arc).unwrap();
        assert_eq!(pv.candidates.len(), 1);
        assert_eq!(pv.candidates[0].name, "Cool Mod");
        cancel(&pv.session);
        let _ = fs::remove_dir_all(&g);
    }

    #[test]
    fn a_numbered_or_off_installed_copy_is_replaced_in_place() {
        let g = tmp("inplace");
        let mods = g.join("mods");
        fs::create_dir_all(mods.join("03-Alpha/romfs")).unwrap();
        fs::create_dir_all(mods.join("_Beta/romfs")).unwrap();
        let arc = g.join("p.zip");
        zip_of(&arc, &[("Alpha/romfs/x.bin", b"1"), ("Beta/romfs/y.bin", b"1")]);
        let pv = inspect(&mods, &arc).unwrap();
        let names: Vec<_> = pv.candidates.iter().map(|c| (c.name.as_str(), c.exists)).collect();
        assert_eq!(names, vec![("03-Alpha", true), ("_Beta", true)]);
        cancel(&pv.session);
        let _ = fs::remove_dir_all(&g);
    }

    #[test]
    fn a_mod_left_half_replaced_gets_its_name_back() {
        let g = tmp("stale");
        let mods = g.join("mods");
        fs::create_dir_all(mods.join(".oc-install-old-1-2-Gamma/romfs")).unwrap();
        fs::create_dir_all(mods.join(".oc-install-new-1-3/romfs")).unwrap();
        let arc = g.join("e.zip");
        zip_of(&arc, &[("readme.txt", b"x")]);
        let _ = inspect(&mods, &arc);
        assert!(mods.join("Gamma/romfs").is_dir());
        assert!(!mods.join(".oc-install-new-1-3").exists());
        let _ = fs::remove_dir_all(&g);
    }

    #[test]
    fn the_copy_is_capped_whatever_the_header_says() {
        let g = tmp("cap");
        let src = g.join("big");
        fs::write(&src, vec![0u8; 4096]).unwrap();
        let mut f = File::open(&src).unwrap();
        assert!(copy_capped(&mut f, &g.join("out"), 1000).is_err());
        let mut f = File::open(&src).unwrap();
        assert_eq!(copy_capped(&mut f, &g.join("out2"), 4096).unwrap(), 4096);
        let _ = fs::remove_dir_all(&g);
    }
}
