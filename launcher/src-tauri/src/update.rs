// SPDX-License-Identifier: GPL-3.0-or-later
//! Updates of the release package from inside the launcher: asks GitHub for the latest release, downloads its package for this
//! platform, checks it against the SHA-256 digest GitHub lists for the asset, unpacks it and moves the new files over the
//! install folder. Everything the old package had is moved to update/old first and moved back if any step fails.
//! The player's files (ObeliskChamber.exe, ObeliskChamber.ini, controls.ini, save/, shader_cache/, build/, logs) are not in the zip and stay as they are.
//! Afterwards the new package's `fefw_build.py --check` says whether ObeliskChamber.exe has to be built again (Set up).

use crate::http::Get;
use serde::{Deserialize, Serialize};
use std::fs;
use std::io::Read;
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Mutex;
use std::time::Duration;

/// The GitHub repository whose releases the launcher follows: this fork's, unless FEFW_UPDATE_REPO names another at build time.
/// (The original's repository, Goldoire/fefw-recomp, no longer exists; a launcher following it would offer the releases of whoever
/// registered that name next.)
pub const REPO: &str = match option_env!("FEFW_UPDATE_REPO") {
    Some(r) => r,
    None => "xinthefreefallxai/ObeliskChamber",
};
/// FEFW_BUILD_ID at build time: the release tag this launcher was built for (a fork tagging its releases by commit). Any other
/// latest release then counts as newer, as tags like that have no order.
pub const BUILD_ID: Option<&str> = option_env!("FEFW_BUILD_ID");
/// The release asset for this platform, and files a downloaded package must have.
#[cfg(windows)]
const PACKAGE: (&str, &str, [&str; 4]) = ("-win64.zip", "Windows", ["ObeliskChamber-launcher.exe", "fefw_rt.dll", "tools/build/fefw_build.py", "tools/python/python.exe"]);
#[cfg(not(windows))]
const PACKAGE: (&str, &str, [&str; 4]) =
    ("-linux-x64.tar.gz", "Linux", ["ObeliskChamber-launcher.AppImage", "fefw_rt.dll", "tools/build/fefw_build.py", "tools/python/bin/python3"]);
const AGENT: &str = "fefw-launcher";
const TAR: &str = if cfg!(windows) { "tar.exe" } else { "tar" };
/// The launcher's working folder inside the install folder: downloads, the unpacked package, the previous version's files.
const WORK: &str = "update";

#[derive(Serialize, Deserialize, Clone, Default)]
pub struct Release {
    pub version: String,
    pub name: String,
    pub notes: String,
    pub page: String,
    pub asset_name: String,
    pub asset_url: String,
    pub size: u64,
    /// lowercase hex; empty when GitHub lists no digest (the update then refuses to install)
    pub sha256: String,
}

#[derive(Serialize, Clone, Default)]
pub struct Check {
    pub current: String,
    pub latest: Option<Release>,
    pub newer: bool,
    /// false when the launcher runs in a checkout of the repository (updates come from git there)
    pub package: bool,
}

#[derive(Serialize, Clone, Default)]
pub struct Status {
    /// idle, running, done, error
    pub state: String,
    /// download, verify, unpack, install, check
    pub phase: String,
    pub done: u64,
    pub total: u64,
    pub message: String,
    pub version: String,
    /// after an install: whether Set up has to build ObeliskChamber.exe again (None: could not tell)
    pub rebuild: Option<bool>,
    pub rebuild_reason: String,
}

#[derive(Default)]
pub struct Shared {
    pub status: Mutex<Status>,
    pub cancel: AtomicBool,
    /// An update that never ended could not be undone at start (cleanup): the package's files are a mix of two versions, so Play
    /// and Set up refuse until the launcher starts again with nothing holding them.
    pub unfinished: Mutex<Option<String>>,
}

/// "v1.2.3" or "1.2.3-x" -> (1, 2, 3)
pub fn parse_version(s: &str) -> Option<(u64, u64, u64)> {
    let s = s.trim().trim_start_matches(['v', 'V']);
    let mut it = s.split('.').map(|p| p.chars().take_while(|c| c.is_ascii_digit()).collect::<String>().parse::<u64>().ok());
    Some((it.next()??, it.next().flatten().unwrap_or(0), it.next().flatten().unwrap_or(0)))
}

pub(crate) fn system_tool(name: &str) -> PathBuf {
    if !cfg!(windows) {
        return PathBuf::from(name.trim_end_matches(".exe")); // curl and tar from PATH
    }
    let root = std::env::var_os("SystemRoot").map(PathBuf::from).unwrap_or_else(|| PathBuf::from(r"C:\Windows"));
    let p = root.join("System32").join(name);
    if p.is_file() { p } else { PathBuf::from(name) }
}

/// The latest published release of REPO and its package for this platform. A release without one (Linux, while only the Windows
/// zip is published) comes back with an empty asset: it can be shown, not installed.
pub fn latest() -> Result<Release, String> {
    let url = format!("https://api.github.com/repos/{REPO}/releases/latest");
    let out = Get::github(&url)
        .output()
        .map_err(|e| format!("Cannot start release check: {e}"))?;
    if !out.status.success() {
        return Err(format!("Could not reach GitHub: {}", String::from_utf8_lossy(&out.stderr).trim()));
    }
    let v: serde_json::Value = serde_json::from_slice(&out.stdout).map_err(|e| format!("GitHub sent an unexpected answer: {e}"))?;
    let tag = v["tag_name"].as_str().unwrap_or_default();
    let version = tag.trim_start_matches(['v', 'V']).to_string();
    let assets = v["assets"].as_array().cloned().unwrap_or_default();
    let none = serde_json::Value::Null;
    let zip = assets.iter().find(|a| a["name"].as_str().is_some_and(|n| (n.starts_with("ObeliskChamber-") || n.starts_with("fefw-recomp-")) && n.ends_with(PACKAGE.0))).unwrap_or(&none);
    let digest = zip["digest"].as_str().unwrap_or_default();
    Ok(Release {
        name: v["name"].as_str().filter(|s| !s.is_empty()).unwrap_or(tag).to_string(),
        notes: v["body"].as_str().unwrap_or_default().replace("\r\n", "\n"),
        page: v["html_url"].as_str().unwrap_or_default().to_string(),
        asset_name: zip["name"].as_str().unwrap_or_default().to_string(),
        asset_url: zip["browser_download_url"].as_str().unwrap_or_default().to_string(),
        size: zip["size"].as_u64().unwrap_or(0),
        sha256: digest.strip_prefix("sha256:").unwrap_or("").to_ascii_lowercase(),
        version,
    })
}

pub fn check(current: &str, package: bool) -> Result<Check, String> {
    let rel = latest()?;
    let newer = match BUILD_ID {
        Some(_) => !rel.version.is_empty() && rel.version != current.trim_start_matches(['v', 'V']),
        None => matches!((parse_version(&rel.version), parse_version(current)), (Some(a), Some(b)) if a > b),
    };
    Ok(Check { current: current.to_string(), latest: Some(rel), newer, package })
}

pub(crate) fn sha256_file(path: &Path) -> Result<String, String> {
    use sha2::{Digest, Sha256};
    let mut f = fs::File::open(path).map_err(|e| format!("cannot read {}: {e}", path.display()))?;
    let mut h = Sha256::new();
    let mut buf = vec![0u8; 1 << 20];
    loop {
        let n = f.read(&mut buf).map_err(|e| format!("cannot read {}: {e}", path.display()))?;
        if n == 0 {
            break;
        }
        h.update(&buf[..n]);
    }
    Ok(h.finalize().iter().map(|b| format!("{b:02x}")).collect())
}

/// `locales/.shipped`: one line per language table the launcher put in that folder, `<sha256> <file name>`, the hash of the copy it
/// put there. A table whose hash still matches was not edited by the player, so a newer shipped one may replace it; a table that
/// differs is the player's own and stays. (Not a .json or .ini file: the launcher reads packs from *.json there, the game *.ini.)
pub(crate) const SHIPPED: &str = ".shipped";

pub(crate) fn shipped_read(locales: &Path) -> std::collections::HashMap<String, String> {
    fs::read_to_string(locales.join(SHIPPED))
        .unwrap_or_default()
        .lines()
        .filter_map(|l| l.split_once(' ').map(|(h, n)| (n.trim().to_ascii_lowercase(), h.trim().to_string())))
        .collect()
}

pub(crate) fn shipped_write(locales: &Path, map: &std::collections::HashMap<String, String>) {
    let mut lines: Vec<String> = map.iter().map(|(n, h)| format!("{h} {n}")).collect();
    lines.sort();
    let _ = fs::write(locales.join(SHIPPED), lines.join("\n") + "\n");
}

/// Whether the language table at `target` may be replaced by the shipped copy `new_hash`: it is the copy the launcher put there
/// (its hash is the recorded one). With no record for it (an install from before the record), the table there is taken to be one an
/// earlier package shipped: it is replaced, and a copy kept as `<name>.bak` when it differs, in case the player had edited it.
pub(crate) fn shipped_replaceable(target: &Path, record: &std::collections::HashMap<String, String>, new_hash: &str) -> bool {
    let Ok(have) = sha256_file(target) else { return false };
    if have == new_hash {
        return false; // already the same table
    }
    let name = target.file_name().map(|n| n.to_string_lossy().to_ascii_lowercase()).unwrap_or_default();
    match record.get(&name) {
        Some(h) => *h == have,
        None => {
            let mut bak = target.as_os_str().to_owned();
            bak.push(".bak");
            fs::copy(target, PathBuf::from(bak)).is_ok()
        }
    }
}

/// Runs one update: download, verify, unpack, install, check. `emit` gets every status change.
pub struct Run<'a> {
    pub shared: &'a Shared,
    pub install: PathBuf,
    pub game_dir: PathBuf,
    pub emit: &'a dyn Fn(Status),
}

impl Run<'_> {
    fn set(&self, phase: &str, done: u64, total: u64, message: &str) {
        let s = {
            let mut st = self.shared.status.lock().unwrap();
            st.state = "running".into();
            st.phase = phase.into();
            st.done = done;
            st.total = total;
            st.message = message.into();
            st.clone()
        };
        (self.emit)(s);
    }

    fn cancelled(&self) -> Result<(), String> {
        if self.shared.cancel.load(Ordering::SeqCst) { Err("Update cancelled.".into()) } else { Ok(()) }
    }

    pub fn run(&self, rel: &Release) -> Result<Status, String> {
        if rel.sha256.len() != 64 {
            return Err("GitHub lists no checksum for this download, so it cannot be verified. Download the package from the release page instead.".into());
        }
        if rel.asset_name.contains(['/', '\\']) || rel.asset_name.contains("..") {
            return Err("The release's file name is not usable.".into());
        }
        let work = self.install.join(WORK);
        fs::create_dir_all(&work).map_err(|e| format!("cannot create {}: {e}", work.display()))?;
        let zip = self.download(rel, &work)?;
        self.cancelled()?;
        let top = self.unpack(&zip, &work.join("stage"))?;
        self.cancelled()?;
        self.set("install", 0, 0, "Installing");
        let installed = install(&self.install, &top, &work.join("old"));
        // even a failed install may have changed the tools for a moment: check again either way
        crate::setup::forget_build_check();
        installed?;
        let _ = fs::remove_file(&zip);
        let _ = fs::remove_dir_all(work.join("stage"));
        self.set("check", 0, 0, "Checking whether the game has to be built again");
        let (rebuild, reason) = rebuild_needed(&self.install, &self.game_dir);
        let st = Status {
            state: "done".into(),
            phase: "done".into(),
            message: format!("Version {} is installed. Restart the launcher to use it.", rel.version),
            version: rel.version.clone(),
            rebuild,
            rebuild_reason: reason,
            ..Default::default()
        };
        Ok(st)
    }

    fn download(&self, rel: &Release, work: &Path) -> Result<PathBuf, String> {
        let zip = work.join(&rel.asset_name);
        // a finished download of the same file from an earlier attempt
        if zip.is_file() && fs::metadata(&zip).map(|m| m.len()).unwrap_or(0) == rel.size && sha256_file(&zip)? == rel.sha256 {
            return Ok(zip);
        }
        let part = work.join(format!("{}.part", rel.asset_name));
        let _ = fs::remove_file(&zip);
        let _ = fs::remove_file(&part);
        let mut child = Get { retries: 3, stall: 60, ..Default::default() }
            .command(AGENT, &rel.asset_url, Some(&part))
            .stdout(Stdio::null())
            .stderr(Stdio::piped())
            .spawn()
            .map_err(|e| format!("Cannot start update download: {e}"))?;
        let mb = |b: u64| b as f64 / (1024.0 * 1024.0);
        let status = loop {
            if let Some(s) = child.try_wait().map_err(|e| e.to_string())? {
                break s;
            }
            if self.shared.cancel.load(Ordering::SeqCst) {
                let _ = child.kill();
                let _ = child.wait();
                let _ = fs::remove_file(&part);
                return Err("Update cancelled.".into());
            }
            let got = fs::metadata(&part).map(|m| m.len()).unwrap_or(0);
            self.set("download", got, rel.size, &format!("Downloading {} ({:.0} of {:.0} MiB)", rel.asset_name, mb(got), mb(rel.size)));
            std::thread::sleep(Duration::from_millis(250));
        };
        if !status.success() {
            let mut err = String::new();
            if let Some(mut e) = child.stderr.take() {
                let _ = e.read_to_string(&mut err);
            }
            let _ = fs::remove_file(&part);
            return Err(format!("The download failed: {}", err.trim()));
        }
        self.set("verify", 0, 0, "Checking the download");
        let got = sha256_file(&part)?;
        if got != rel.sha256 {
            let _ = fs::remove_file(&part);
            return Err(format!("The download is damaged (SHA-256 {got}, expected {}). Try again.", rel.sha256));
        }
        fs::rename(&part, &zip).map_err(|e| format!("cannot rename {}: {e}", part.display()))?;
        Ok(zip)
    }

    /// Unpacks the zip into `stage` and returns its package folder (ObeliskChamber-<version>/).
    fn unpack(&self, zip: &Path, stage: &Path) -> Result<PathBuf, String> {
        self.set("unpack", 0, 0, "Unpacking");
        if stage.exists() {
            fs::remove_dir_all(stage).map_err(|e| format!("cannot clear {}: {e}", stage.display()))?;
        }
        fs::create_dir_all(stage).map_err(|e| format!("cannot create {}: {e}", stage.display()))?;
        unpack_release(zip, stage)?;
        let dirs: Vec<PathBuf> = fs::read_dir(stage).map_err(|e| e.to_string())?.flatten().map(|e| e.path()).filter(|p| p.is_dir()).collect();
        let top = match dirs.as_slice() {
            [one] => one.clone(),
            _ => return Err("The package does not have the expected layout.".into()),
        };
        for need in PACKAGE.2 {
            // a package from before the rename has the launcher under its old name
            if !top.join(need).is_file() && !top.join(need.replace("ObeliskChamber-launcher", "fefw-launcher")).is_file() {
                return Err(format!("The package is missing {need}."));
            }
        }
        Ok(top)
    }
}

fn unpack_release(archive: &Path, stage: &Path) -> Result<(), String> {
    #[cfg(windows)]
    if crate::webview2::wine() {
        return unpack_zip(archive, stage).map_err(|e| format!("Unpacking failed: {e}"));
    }
    let mut c = Command::new(system_tool(TAR));
    // -m: ignore timestamps unsupported by the destination filesystem.
    c.arg("-xmf").arg(archive).arg("-C").arg(stage);
    crate::setup::quiet(&mut c);
    let out = c.stdin(Stdio::null()).output().map_err(|e| format!("cannot run {TAR}: {e}"))?;
    if !out.status.success() && !only_time_errors(&String::from_utf8_lossy(&out.stderr)) {
        return Err(format!("Unpacking failed: {}", String::from_utf8_lossy(&out.stderr).trim()));
    }
    Ok(())
}

// The verified Windows release contains only files and directories. Proton
// doesn't supply tar.exe. Write into the new, empty staging directory only.
#[cfg(any(windows, test))]
fn unpack_zip(path: &Path, stage: &Path) -> zip::result::ZipResult<()> {
    let mut archive = zip::ZipArchive::new(fs::File::open(path)?)?;
    for i in 0..archive.len() {
        let mut entry = archive.by_index(i)?;
        let name = entry.name().replace('\\', "/");
        let relative = Path::new(&name);
        if entry.is_symlink() || name.contains(':') || name.is_empty()
            || relative.components().any(|c| !matches!(c, std::path::Component::Normal(_))) {
            return Err(zip::result::ZipError::InvalidArchive("Invalid release path".into()));
        }
        let dest = stage.join(relative);
        if entry.is_dir() {
            fs::create_dir_all(dest)?;
        } else {
            fs::create_dir_all(dest.parent().unwrap())?;
            std::io::copy(&mut entry, &mut fs::File::create_new(dest)?)?;
        }
    }
    Ok(())
}

/// True when every line tar printed is a failure to set a file time (the contents were written). The package check after
/// unpacking still catches a missing file.
fn only_time_errors(stderr: &str) -> bool {
    let mut any = false;
    for l in stderr.lines().map(str::trim).filter(|l| !l.is_empty()) {
        let l = l.to_ascii_lowercase();
        if l.contains("error exit delayed") {   // bsdtar's closing line after any non-fatal error
            continue;
        }
        if !l.contains("can't restore time") && !l.contains("cannot utime") {
            return false;
        }
        any = true;
    }
    any
}

/// Files of a tree, as paths relative to `root` (sorted).
fn walk(root: &Path) -> Vec<PathBuf> {
    let mut out = Vec::new();
    let mut stack = vec![PathBuf::new()];
    while let Some(rel) = stack.pop() {
        let Ok(rd) = fs::read_dir(root.join(&rel)) else { continue };
        for e in rd.flatten() {
            let r = rel.join(e.file_name());
            match e.file_type() {
                Ok(ft) if ft.is_dir() => stack.push(r),
                Ok(_) => out.push(r),
                Err(_) => {}
            }
        }
    }
    out.sort();
    out
}

/// fs::rename with a few retries: antivirus scanners and the search indexer hold new files open for a moment.
pub(crate) fn rename_retry(from: &Path, to: &Path) -> std::io::Result<()> {
    let mut wait = 100;
    loop {
        match fs::rename(from, to) {
            // an antivirus scan or a sync client holding the file: access denied (5), sharing violation (32) or lock violation (33)
            Err(e) if wait <= 1600 && (e.kind() == std::io::ErrorKind::PermissionDenied || (cfg!(windows) && matches!(e.raw_os_error(), Some(5 | 32 | 33)))) => {
                std::thread::sleep(Duration::from_millis(wait));
                wait *= 2;
            }
            r => return r,
        }
    }
}

/// Puts the new package `top` in place over `install`, file by file (a folder cannot be renamed while anything holds a handle
/// under it, a file can). Each old file goes to `old` first: the files the new package replaces, and in the package's own folders
/// (those the new package has, such as tools/) the files it no longer has. Anything else in the install folder (ObeliskChamber.exe,
/// ObeliskChamber.ini, save/, shader_cache/, build/) is left alone. Any failure moves back what was already moved. The running launcher
/// can be moved too (Windows allows renaming a running exe; on Linux the running AppImage keeps its old file until it exits).
pub fn install(install: &Path, top: &Path, old: &Path) -> Result<(), String> {
    let journal = journal_of(old);
    if journal.exists() {
        // an earlier install that never ended: its old files are the only copy of the previous version
        recover(install, old)?;
    }
    if old.exists() {
        fs::remove_dir_all(old).map_err(|e| format!("cannot clear {} (close any program using it): {e}", old.display()))?;
    }
    fs::create_dir_all(old).map_err(|e| format!("cannot create {}: {e}", old.display()))?;
    let new_files = walk(top);
    let new_set: std::collections::HashSet<&PathBuf> = new_files.iter().collect();
    // the package's own folders: their files that the new package does not have are stale
    let mut stale = Vec::new();
    for e in fs::read_dir(top).map_err(|e| e.to_string())?.flatten() {
        if e.path().is_dir() {
            let name = PathBuf::from(e.file_name());
            // locales/ holds the shipped language tables, but the player may have put their own translation there too:
            // a table the package does not ship is not stale, it is theirs.
            if name.to_string_lossy().eq_ignore_ascii_case("locales") {
                continue;
            }            stale.extend(walk(&install.join(&name)).into_iter().map(|r| name.join(r)).filter(|r| !new_set.contains(r)));
        }
    }
    // the shipped language tables (locales/<file>): their hashes, for locales/.shipped
    let locales = install.join("locales");
    let record = shipped_read(&locales);
    let tables: std::collections::HashMap<PathBuf, String> = new_files
        .iter()
        .filter(|r| r.components().count() == 2 && r.components().next().is_some_and(|c| c.as_os_str().to_string_lossy().eq_ignore_ascii_case("locales")))
        .filter(|r| r.extension().and_then(|x| x.to_str()).is_some_and(|x| x.eq_ignore_ascii_case("ini") || x.eq_ignore_ascii_case("json")))
        .filter_map(|r| sha256_file(&top.join(r)).ok().map(|h| (r.clone(), h)))
        .collect();
    // The journal names the files this install adds (nothing of theirs is in old/). While it exists the install has not ended:
    // the next start (cleanup) or the next install puts old/ back and takes those files away, rather than deleting old/.
    let added: Vec<String> = new_files.iter().filter(|r| fs::symlink_metadata(install.join(r)).is_err()).map(|r| r.to_string_lossy().into_owned()).collect();
    fs::write(&journal, added.join("\n")).map_err(|e| format!("cannot write {}: {e}", journal.display()))?;
    // (relative path, the old file was moved to old/, a new file was moved in)
    let mut done: Vec<(PathBuf, bool, bool)> = Vec::new();
    let mut step = || -> Result<(), String> {
        let aside = |rel: &Path| -> Result<(), String> {
            let target = install.join(rel);
            let dest = old.join(rel);
            if let Some(d) = dest.parent() {
                fs::create_dir_all(d).map_err(|e| format!("cannot create {}: {e}", d.display()))?;
            }
            rename_retry(&target, &dest).map_err(|e| format!("cannot move {} aside (is the game or another program using it?): {e}", target.display()))
        };
        for rel in &stale {
            aside(rel)?;
            done.push((rel.clone(), true, false));
        }
        for rel in &new_files {
            let target = install.join(rel);
            // symlink_metadata: a symlink (python-build-standalone has them) whose target was moved aside still counts
            let had = fs::symlink_metadata(&target).is_ok();
            // a language table is added, never replaced: the copy in the install folder may be the player's own.
            let shared = rel.components().next().is_some_and(|c| c.as_os_str().to_string_lossy().eq_ignore_ascii_case("locales"));
            if had && shared && !tables.get(rel).is_some_and(|h| shipped_replaceable(&target, &record, h)) {
                continue;
            }
            if had {
                aside(rel)?;
            }
            done.push((rel.clone(), had, false));
            if let Some(d) = target.parent() {
                fs::create_dir_all(d).map_err(|e| format!("cannot create {}: {e}", d.display()))?;
            }
            rename_retry(&top.join(rel), &target).map_err(|e| format!("cannot put {} in place: {e}", target.display()))?;
            done.last_mut().unwrap().2 = true;
        }
        Ok(())
    };
    if let Err(e) = step() {
        let mut lost = 0;
        for (rel, had, placed) in done.iter().rev() {
            let target = install.join(rel);
            // a new file that cannot be taken away (in use) where nothing was before counts as not undone: the journal names it,
            // so the next start (recover) takes it away; where an old file was, putting that back replaces it
            if *placed && fs::remove_file(&target).is_err() && !*had && fs::symlink_metadata(&target).is_ok() {
                lost += 1;
            }
            if *had && rename_retry(&old.join(rel), &target).is_err() {
                lost += 1;
            }
        }
        if lost > 0 {
            // the journal stays: the next start puts back what is still in old/
            return Err(format!("{e} {lost} files could not be put back or taken away yet; the previous version's files are in {} and the launcher finishes undoing the update when it starts again.", old.display()));
        }
        let _ = fs::remove_file(&journal);
        return Err(format!("{e} Nothing was changed."));
    }
    let _ = fs::remove_file(&journal);
    let mut record = record;
    for (rel, h) in &tables {
        if fs::read(install.join(rel)).is_ok() && sha256_file(&install.join(rel)).as_deref() == Ok(h.as_str()) {
            record.insert(rel.file_name().unwrap_or_default().to_string_lossy().to_ascii_lowercase(), h.clone());
        }
    }
    if !tables.is_empty() {
        shipped_write(&locales, &record);
    }
    Ok(())
}

/// Whether the installed package's tools would rebuild ObeliskChamber.exe: the package's own `fefw_build.py --check`.
pub fn rebuild_needed(install: &Path, game_dir: &Path) -> (Option<bool>, String) {
    let tools = install.join("tools");
    if !game_dir.join("ObeliskChamber.exe").is_file() {
        return (Some(true), "ObeliskChamber.exe is not built yet".into());
    }
    let mut c = crate::setup::python_cmd(&crate::setup::package_python(&tools));
    c.arg(tools.join("build").join("fefw_build.py")).arg("--check").arg("--game").arg(game_dir);
    // the build for this processor, as Set up's check passes it (setup.rs): without it the check compares against the default
    // build and can call the right ObeliskChamber.exe out of date, or miss one built for the other processor (fefw-recomp #172)
    if let Some(v) = crate::cpu::build_variant() {
        c.args(["--cpu", v]);
    }
    crate::setup::quiet(&mut c);
    match c.stdin(Stdio::null()).output() {
        Ok(o) => {
            let text = String::from_utf8_lossy(&o.stdout).to_string() + &String::from_utf8_lossy(&o.stderr);
            let last = text.lines().map(str::trim).filter(|l| !l.is_empty()).last().unwrap_or_default();
            // --check prints {"current": ..., "reason": "..."}
            let reason = serde_json::from_str::<serde_json::Value>(last).ok().and_then(|v| v["reason"].as_str().map(String::from)).unwrap_or_else(|| last.to_string());
            (Some(!o.status.success()), reason)
        }
        Err(e) => (None, format!("cannot run the build check: {e}")),
    }
}

/// trash/<n> that is not taken yet (a file moved there by an earlier recover in this session may still be the running launcher).
fn free_name(trash: &Path, n: &mut u32) -> PathBuf {
    loop {
        let t = trash.join(format!("{n}"));
        *n += 1;
        if fs::symlink_metadata(&t).is_err() {
            return t;
        }
    }
}

fn journal_of(old: &Path) -> PathBuf {
    old.with_file_name("installing")
}

/// Undoes an install that never ended (the launcher was closed, crashed or the PC turned off during it): every file in `old` goes
/// back, and the files the install added (named in the journal) go. A file in the way is moved to `old`/../trash first (the running
/// launcher can be renamed but not replaced); trash is emptied by the next cleanup. Err, with the journal kept, when anything could
/// not be put back.
fn recover(install: &Path, old: &Path) -> Result<(), String> {
    let journal = journal_of(old);
    let trash = old.with_file_name("trash");
    let added = fs::read_to_string(&journal).unwrap_or_default();
    let mut failed = 0;
    let mut added_left = 0;
    let mut n = 0;
    for rel in walk(old) {
        let target = install.join(&rel);
        if fs::symlink_metadata(&target).is_ok() {
            let t = free_name(&trash, &mut n);
            let _ = fs::create_dir_all(&trash);
            if rename_retry(&target, &t).is_err() {
                failed += 1;
                continue;
            }
        }
        if let Some(d) = target.parent() {
            let _ = fs::create_dir_all(d);
        }
        if rename_retry(&old.join(&rel), &target).is_err() {
            failed += 1;
        }
    }
    for rel in added.lines().map(str::trim).filter(|l| !l.is_empty()) {
        let target = install.join(rel);
        if target.starts_with(install) && !rel.contains("..") && fs::symlink_metadata(&target).is_ok() {
            let t = free_name(&trash, &mut n);
            let _ = fs::create_dir_all(&trash);
            if rename_retry(&target, &t).is_err() {
                added_left += 1; // the journal stays, so the next start tries again
            }
        }
    }
    if failed > 0 || added_left > 0 {
        return Err(format!("An earlier update did not finish and {} files could not be put back from {} or taken away. Close every program using the launcher's folder and start the launcher again.", failed + added_left, old.display()));
    }
    let _ = fs::remove_file(&journal);
    Ok(())
}

/// At start: puts back an install that never ended (recover), then removes what an earlier update left behind (the previous
/// version, downloads, the unpacked package). Err: an install could not be undone, and old/ is kept.
pub fn cleanup(install: &Path) -> Result<(), String> {
    let work = install.join(WORK);
    if work.is_dir() {
        let old = work.join("old");
        if journal_of(&old).exists() {
            recover(install, &old)?;
        }
        let _ = fs::remove_dir_all(work.join("trash"));
        let _ = fs::remove_dir_all(&old);
        let _ = fs::remove_dir_all(work.join("stage"));
        if let Ok(rd) = fs::read_dir(&work) {
            for e in rd.flatten() {
                if e.path().extension().is_some_and(|x| x == "part") {
                    let _ = fs::remove_file(e.path());
                }
            }
        }
        let _ = fs::remove_dir(&work); // only when empty: a finished download is kept for a retry
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn proton_zip_extracts_package_files_and_rejects_invalid_names() {
        use std::io::Write;
        let root = tmp("zip");
        let package = root.join("package.zip");
        let stage = root.join("stage");
        for name in ["pkg/tools/example.txt", "../outside", "pkg/..\\../outside", "C:/outside"] {
            let mut z = zip::ZipWriter::new(fs::File::create(&package).unwrap());
            z.start_file(name, zip::write::SimpleFileOptions::default()).unwrap();
            z.write_all(b"hello").unwrap();
            z.finish().unwrap();
            let result = unpack_zip(&package, &stage);
            if name == "pkg/tools/example.txt" {
                result.unwrap();
                assert_eq!(get(stage.join(name)), "hello");
            } else {
                assert!(result.is_err(), "{name}");
            }
        }
        assert!(!root.join("outside").exists());
        fs::remove_dir_all(root).unwrap();
    }

    #[cfg(windows)]
    #[test]
    #[ignore = "run the test exe next to the packaged launcher under Proton with network access"]
    fn proton_online_services() {
        assert!(crate::webview2::wine() && crate::package_tools().is_some());
        let root = tmp("online");
        let page = crate::mod_browse::browse_mods("", "gamebanana", "likes", "", 1);
        assert!(!page.items.is_empty(), "{:?}", page.gamebanana_error);
        crate::mod_browse::fetch_mod_detail("", "gamebanana", &page.items[0].id).unwrap();
        let trinity = crate::trinity::latest().unwrap();
        crate::trinity::install_release(&trinity, &root.join("mods"), &root.join("work")).unwrap();
        let shared = Shared::default();
        let run = Run { shared: &shared, install: root.clone(), game_dir: root.clone(), emit: &|_| {} };
        let rel = latest().unwrap();
        let archive = run.download(&rel, &root).unwrap();
        let top = run.unpack(&archive, &root.join("stage")).unwrap();
        assert!(top.join("recomplauncher.json").is_file());
        fs::remove_dir_all(root).unwrap();
    }

    #[test]
    fn another_launcher_leaves_a_live_update_alone() {
        let dir = std::env::temp_dir().join(format!("oc-live-update-{}", std::process::id()));
        let stage = dir.join(WORK).join("stage");
        fs::create_dir_all(&stage).unwrap();
        let worker = crate::reserve(&dir).unwrap();
        crate::cleanup_when_idle(&dir).unwrap();
        assert!(stage.exists());
        drop(worker);
        crate::cleanup_when_idle(&dir).unwrap();
        assert!(!stage.exists());
        fs::remove_dir_all(dir).unwrap();
    }

    #[test]
    fn unpacking_tolerates_only_time_errors() {
        // #129: tar could not set the file times (some Windows file systems); the files themselves were written
        assert!(only_time_errors("ObeliskChamber-0.1.7/ObeliskChamber.exe: Can't restore time: Invalid argument\nObeliskChamber-0.1.7/LEGAL.txt: Can't restore time: Invalid argument\n"));
        assert!(only_time_errors("a: Can't restore time: Invalid argument\ntar.exe: Error exit delayed from previous errors.\n"));
        assert!(!only_time_errors("a: Can't restore time: Invalid argument\ntar: b: Cannot open: Permission denied\n"));
        assert!(!only_time_errors("tar.exe: Error exit delayed from previous errors.\n"));
        assert!(!only_time_errors("ObeliskChamber-0.1.7/a: Cannot open: No space left on device"));
        assert!(!only_time_errors(""));
    }

    #[test]
    fn versions() {
        assert_eq!(parse_version("v0.1.2"), Some((0, 1, 2)));
        assert_eq!(parse_version("1.10"), Some((1, 10, 0)));
        assert_eq!(parse_version("0.2.0-rc1"), Some((0, 2, 0)));
        assert!(parse_version("0.1.10") > parse_version("0.1.9"));
        assert_eq!(parse_version("dev"), None);
    }

    fn tmp(name: &str) -> PathBuf {
        let d = std::env::temp_dir().join(format!("fefw-upd-{}-{name}", std::process::id()));
        let _ = fs::remove_dir_all(&d);
        fs::create_dir_all(&d).unwrap();
        d
    }
    fn put(p: PathBuf, s: &str) {
        fs::create_dir_all(p.parent().unwrap()).unwrap();
        fs::write(p, s).unwrap();
    }
    fn get(p: PathBuf) -> String {
        fs::read_to_string(p).unwrap_or_else(|_| "<none>".into())
    }

    #[test]
    fn install_replaces_package_files_only() {
        let (inst, top, old) = (tmp("i1"), tmp("t1"), tmp("o1").join("old"));
        put(inst.join("fefw_rt.dll"), "old dll");
        put(inst.join("tools/a.py"), "old a");
        put(inst.join("tools/gone.py"), "stale");
        put(inst.join("ObeliskChamber.ini"), "player ini");
        put(inst.join("save/x"), "player save");
        put(top.join("fefw_rt.dll"), "new dll");
        put(top.join("tools/a.py"), "new a");
        put(top.join("tools/sub/b.py"), "new b");
        install(&inst, &top, &old).unwrap();
        assert_eq!(get(inst.join("fefw_rt.dll")), "new dll");
        assert_eq!(get(inst.join("tools/a.py")), "new a");
        assert_eq!(get(inst.join("tools/sub/b.py")), "new b");
        assert!(!inst.join("tools/gone.py").exists());
        assert_eq!(get(inst.join("ObeliskChamber.ini")), "player ini");
        assert_eq!(get(inst.join("save/x")), "player save");
        assert_eq!(get(old.join("fefw_rt.dll")), "old dll");
        assert_eq!(get(old.join("tools/gone.py")), "stale");
    }

    #[test]
    fn install_adds_language_tables_without_replacing_the_players_own() {
        let (inst, top, old) = (tmp("i3"), tmp("t3"), tmp("o3").join("old"));
        put(inst.join("locales/zh.ini"), "an earlier shipped zh");
        put(inst.join("locales/mine.ini"), "a table the player wrote");
        put(top.join("locales/zh.ini"), "the shipped zh");
        put(top.join("fefw_rt.dll"), "new dll");
        install(&inst, &top, &old).unwrap();
        // no record yet (an install from before locales/.shipped): the shipped table replaces it, the old copy kept as .bak
        assert_eq!(get(inst.join("locales/zh.ini")), "the shipped zh");
        assert_eq!(get(inst.join("locales/zh.ini.bak")), "an earlier shipped zh");
        // a table only the player has is not treated as stale
        assert_eq!(get(inst.join("locales/mine.ini")), "a table the player wrote");
        assert_eq!(get(inst.join("fefw_rt.dll")), "new dll");
        assert!(!journal_of(&old).exists());

        // recorded now: a newer shipped table replaces the one the launcher put there
        let (top2, old2) = (tmp("t3b"), tmp("o3b").join("old"));
        put(top2.join("locales/zh.ini"), "a newer shipped zh");
        install(&inst, &top2, &old2).unwrap();
        assert_eq!(get(inst.join("locales/zh.ini")), "a newer shipped zh");

        // but not one the player edited since
        put(inst.join("locales/zh.ini"), "the player's own zh");
        let (top3, old3) = (tmp("t3c"), tmp("o3c").join("old"));
        put(top3.join("locales/zh.ini"), "the newest shipped zh");
        install(&inst, &top3, &old3).unwrap();
        assert_eq!(get(inst.join("locales/zh.ini")), "the player's own zh");

        // with no copy there yet, the shipped table is put in place
        let (inst2, top2, old2) = (tmp("i4"), tmp("t4"), tmp("o4").join("old"));
        put(top2.join("locales/zh.ini"), "the shipped zh");
        put(top2.join("fefw_rt.dll"), "new dll");
        install(&inst2, &top2, &old2).unwrap();
        assert_eq!(get(inst2.join("locales/zh.ini")), "the shipped zh");
    }

    #[test]
    fn an_install_that_never_ended_is_undone_at_start() {
        let inst = tmp("i5");
        let work = inst.join(WORK);
        let old = work.join("old");
        // the state an install leaves when the launcher is closed half way: one file moved aside and replaced, one added
        put(inst.join("fefw_rt.dll"), "new dll");
        put(old.join("fefw_rt.dll"), "old dll");
        put(inst.join("tools/b.py"), "added by the new package");
        put(old.join("tools/gone.py"), "stale, moved aside");
        put(inst.join("ObeliskChamber.ini"), "the player's");
        fs::write(journal_of(&old), "tools/b.py\n").unwrap();
        cleanup(&inst).unwrap();
        assert_eq!(get(inst.join("fefw_rt.dll")), "old dll");
        assert_eq!(get(inst.join("tools/gone.py")), "stale, moved aside");
        assert!(!inst.join("tools/b.py").exists());
        assert_eq!(get(inst.join("ObeliskChamber.ini")), "the player's");
        assert!(!journal_of(&old).exists() && !old.exists());
    }

    #[test]
    fn install_rolls_back_on_failure() {
        let (inst, top, old) = (tmp("i2"), tmp("t2"), tmp("o2").join("old"));
        put(inst.join("fefw_rt.dll"), "old dll");
        put(inst.join("tools/a.py"), "old a");
        put(inst.join("tools/gone.py"), "stale");
        put(inst.join("zz"), "a file where the new package has a folder");
        put(top.join("fefw_rt.dll"), "new dll");
        put(top.join("tools/a.py"), "new a");
        put(top.join("zz/inner"), "cannot go under a file");
        // zz is a file in the install but a folder in the package: zz/inner cannot be created, after the other files moved
        assert!(install(&inst, &top, &old).is_err());
        assert_eq!(get(inst.join("fefw_rt.dll")), "old dll");
        assert_eq!(get(inst.join("tools/a.py")), "old a");
        assert_eq!(get(inst.join("tools/gone.py")), "stale");
        assert_eq!(get(inst.join("zz")), "a file where the new package has a folder");
    }

    /// End to end against GitHub: FEFW_UPDATE_TEST_DIR = an unpacked older package (ObeliskChamber-<old>/ contents).
    /// cargo test --release -- --ignored update_end_to_end --nocapture
    #[test]
    #[ignore]
    fn update_end_to_end() {
        let install = PathBuf::from(std::env::var("FEFW_UPDATE_TEST_DIR").expect("FEFW_UPDATE_TEST_DIR"));
        let rel = latest().expect("latest");
        println!("latest {} {} {} sha256 {}", rel.version, rel.asset_name, rel.size, rel.sha256);
        let shared = Shared::default();
        let emit = |s: Status| {
            if s.phase != "download" || s.done % (16 << 20) < 200_000 {
                println!("{} {} {}/{} {}", s.state, s.phase, s.done, s.total, s.message)
            }
        };
        let run = Run { shared: &shared, install: install.clone(), game_dir: install.clone(), emit: &emit };
        let st = run.run(&rel).expect("update");
        println!("done: {} rebuild {:?} ({})", st.message, st.rebuild, st.rebuild_reason);
        assert!(install.join("fefw_rt.dll").is_file() && install.join("tools/build/fefw_build.py").is_file());
        assert!(install.join("update/old/fefw_rt.dll").is_file());
        cleanup(&install).unwrap();
        assert!(!install.join("update/old").exists());
    }
}
