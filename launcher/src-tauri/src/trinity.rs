// SPDX-License-Identifier: GPL-3.0-or-later
//! Trinity Core (XiØN's shared plugin layer, github.com/XiONDiGiTaL/Trinity) as a bundled code mod with updates.
//!
//! The release package carries a pinned, checksum-checked copy in `plugins/TrinityCore/` (game-build/release/trinity.json,
//! make-release.ps1). `ensure_installed` copies it into the game's `mods/TrinityCore/exefs/` when no copy is installed, or over
//! an installed copy whose plugin.json is older. The launcher never loads the DLL: the runtime's code-mod loader does ([fs]
//! dll_mods). `latest` and `install_release` are the online path: the latest stable Trinity release, its Windows x64 archive
//! checked against the release's SHA256SUMS (and GitHub's own digest when it lists one), unpacked into a staging folder and
//! swapped in, the previous folder kept in `mods-removed/`.
//!
//! Rules, from Trinity's docs/HOST-INTEGRATION.md: never downgrade, compare versions not timestamps, keep the player's
//! `.nxp-settings.ini`, replace a folder only once the new one is complete, and an update takes effect at the next game start.
//! Ours on top: a copy the player switched off (`-TrinityCore`, `_TrinityCore`) stays off, and a renamed or reordered copy
//! ("03-TrinityCore") is updated where it is instead of gaining a second copy beside it.
//! The game is a Windows program on every platform the launcher runs on (Proton/Wine on Linux), so the payload is always the
//! Windows x64 one.

use serde::{Deserialize, Serialize};
use std::fs;
use std::io::Read;
use std::path::{Component, Path, PathBuf};
use std::process::Stdio;
use std::time::{SystemTime, UNIX_EPOCH};

pub const REPO: &str = "XiONDiGiTaL/Trinity";
pub const FOLDER: &str = "TrinityCore";
const DLL: &str = "Trinity.dll";
const PLUGIN_ID: &str = "org.xion.trinity.core";
const HOST_ID: &str = "obelisk-chamber";
const SETTINGS: &str = ".nxp-settings.ini";
const ASSET_SUFFIX: &str = "-windows-x64.zip";
const SUMS: &str = "SHA256SUMS";
/// Limits on what an archive may unpack to (the 0.3.0 archive is 17 files and about 200 KB).
const MAX_ENTRIES: usize = 256;
const MAX_ENTRY_BYTES: u64 = 32 << 20;
const MAX_TOTAL_BYTES: u64 = 128 << 20;

#[derive(Deserialize, Default, Clone)]
#[serde(default)]
struct Manifest {
    id: String,
    version: String,
    hosts: Vec<String>,
}

fn read_manifest(path: &Path) -> Option<Manifest> {
    serde_json::from_slice(&fs::read(path).ok()?).ok()
}

fn version_of(s: &str) -> Option<(u64, u64, u64)> {
    crate::update::parse_version(s)
}

/// An installed copy in the mods folder.
#[derive(Serialize, Clone, Debug, PartialEq)]
pub struct Installed {
    /// the folder's name in mods/ as it is on disk ("TrinityCore", "-TrinityCore", "03-TrinityCore")
    pub folder: String,
    pub enabled: bool,
    /// plugin.json's version; None when the folder has no readable plugin.json (a hand-placed DLL: left alone)
    pub version: Option<String>,
    pub has_dll: bool,
    #[serde(skip)]
    pub dir: PathBuf,
}

/// Whether a folder name in mods/ is Trinity Core's, switched off or reordered or not.
pub fn is_trinity_folder(name: &str) -> bool {
    crate::mods::strip_order_prefix(name.trim_start_matches(['-', '_'])).eq_ignore_ascii_case(FOLDER)
}

/// The installed copy: an enabled one first if there are several.
pub fn find_installed(mods: &Path) -> Option<Installed> {
    let mut found: Vec<Installed> = fs::read_dir(mods)
        .ok()?
        .flatten()
        .filter(|e| e.file_type().map(|t| t.is_dir()).unwrap_or(false))
        .filter_map(|e| {
            let folder = e.file_name().to_str()?.to_string();
            if !is_trinity_folder(&folder) {
                return None;
            }
            let dir = e.path();
            Some(Installed {
                enabled: !(folder.starts_with('-') || folder.starts_with('_')),
                version: read_manifest(&dir.join("plugin.json")).map(|m| m.version).filter(|v| !v.is_empty()),
                has_dll: dir.join("exefs").join(DLL).is_file(),
                folder,
                dir,
            })
        })
        .collect();
    found.sort_by_key(|i| (!i.enabled, i.folder.clone()));
    found.into_iter().next()
}

/// The copy the release package carries (plugins/TrinityCore/ beside the launcher; plugins/TrinityCore/exefs/ as Trinity's own
/// drop-in layout is also read).
#[derive(Clone, Debug)]
pub struct Bundled {
    pub version: String,
    dll: PathBuf,
    dir: PathBuf,
}

pub fn bundled(launcher_dir: &Path) -> Option<Bundled> {
    let dir = launcher_dir.join("plugins").join(FOLDER);
    let dll = [dir.join(DLL), dir.join("exefs").join(DLL)].into_iter().find(|p| p.is_file())?;
    let m = read_manifest(&dir.join("plugin.json"))?;
    if m.id != PLUGIN_ID || version_of(&m.version).is_none() {
        return None;
    }
    Some(Bundled { version: m.version, dll, dir })
}

/// Writes `bytes` to `to` through a temporary file beside it, so a failed write leaves the old file whole.
fn write_file(to: &Path, bytes: &[u8]) -> Result<(), String> {
    let tmp = to.with_extension("trinity-tmp");
    fs::write(&tmp, bytes).map_err(|e| format!("cannot write {}: {e}", tmp.display()))?;
    #[cfg(windows)]
    let _ = fs::remove_file(to); // rename does not replace an existing file on every Windows file system
    fs::rename(&tmp, to).map_err(|e| {
        let _ = fs::remove_file(&tmp);
        format!("cannot write {}: {e}", to.display())
    })
}

/// Copies the bundled copy into mods/ when none is installed or the installed one is older. Ok(Some(message)) when a file changed.
pub fn ensure_installed(launcher_dir: &Path, mods: &Path) -> Result<Option<String>, String> {
    let Some(b) = bundled(launcher_dir) else { return Ok(None) };
    let target = match find_installed(mods) {
        None => mods.join(FOLDER),
        Some(i) => match i.version.as_deref().and_then(version_of) {
            // a folder with no readable manifest was put there by hand: not ours to replace
            None => return Ok(None),
            Some(have) if have >= version_of(&b.version).unwrap() && i.has_dll => return Ok(None),
            Some(_) => i.dir,
        },
    };
    let exefs = target.join("exefs");
    fs::create_dir_all(&exefs).map_err(|e| format!("cannot create {}: {e}", exefs.display()))?;
    let read = |p: &Path| fs::read(p).map_err(|e| format!("cannot read {}: {e}", p.display()));
    write_file(&exefs.join(DLL), &read(&b.dll)?)?;
    for name in ["LICENSE", "README.md"] {
        let p = b.dir.join(name);
        if p.is_file() {
            write_file(&target.join(name), &read(&p)?)?;
        }
    }
    // the manifest last: it is what says which version is there
    write_file(&target.join("plugin.json"), &read(&b.dir.join("plugin.json"))?)?;
    Ok(Some(format!("Trinity Core {} installed in mods/{}", b.version, target.file_name().unwrap_or_default().to_string_lossy())))
}

// ---- the online path ----

#[derive(Serialize, Clone, Default, Debug)]
pub struct Release {
    pub version: String,
    pub tag: String,
    pub notes: String,
    pub page: String,
    pub published: String,
    pub asset_name: String,
    pub asset_url: String,
    pub size: u64,
    /// GitHub's own digest of the archive, lowercase hex, or empty
    pub digest: String,
    pub sums_url: String,
}

/// The latest stable Trinity release with a Windows x64 archive and a SHA256SUMS.
pub fn latest() -> Result<Release, String> {
    let url = format!("https://api.github.com/repos/{REPO}/releases/latest");
    let out = crate::update::curl()
        .args(["--retry", "2", "--retry-all-errors", "--max-time", "30", "--header", "Accept: application/vnd.github+json", &url])
        .stdin(Stdio::null())
        .output()
        .map_err(|e| format!("cannot run curl: {e}"))?;
    if !out.status.success() {
        return Err(format!("Could not reach GitHub: {}", String::from_utf8_lossy(&out.stderr).trim()));
    }
    let v: serde_json::Value = serde_json::from_slice(&out.stdout).map_err(|e| format!("GitHub sent an unexpected answer: {e}"))?;
    release_of(&v)
}

fn release_of(v: &serde_json::Value) -> Result<Release, String> {
    let tag = v["tag_name"].as_str().unwrap_or_default().to_string();
    let version = tag.trim_start_matches(['v', 'V']).to_string();
    if version_of(&version).is_none() {
        return Err("The latest Trinity release has no version number.".into());
    }
    let assets = v["assets"].as_array().cloned().unwrap_or_default();
    let named = |pred: &dyn Fn(&str) -> bool| assets.iter().find(|a| a["name"].as_str().is_some_and(pred)).cloned();
    let zip = named(&|n| n.starts_with("Trinity-") && n.ends_with(ASSET_SUFFIX)).ok_or("The latest Trinity release has no Windows x64 archive.")?;
    let sums = named(&|n| n == SUMS).ok_or("The latest Trinity release has no SHA256SUMS, so it cannot be checked.")?;
    let name = zip["name"].as_str().unwrap_or_default().to_string();
    if name.contains(['/', '\\']) || name.contains("..") {
        return Err("The release's file name is not usable.".into());
    }
    Ok(Release {
        version,
        tag,
        notes: v["body"].as_str().unwrap_or_default().replace("\r\n", "\n"),
        page: v["html_url"].as_str().unwrap_or_default().to_string(),
        published: v["published_at"].as_str().unwrap_or_default().to_string(),
        asset_url: zip["browser_download_url"].as_str().unwrap_or_default().to_string(),
        size: zip["size"].as_u64().unwrap_or(0),
        digest: zip["digest"].as_str().and_then(|d| d.strip_prefix("sha256:")).unwrap_or_default().to_ascii_lowercase(),
        sums_url: sums["browser_download_url"].as_str().unwrap_or_default().to_string(),
        asset_name: name,
    })
}

/// The digest SHA256SUMS lists for `name` ("<hex>  <name>" or "<hex> *<name>").
fn listed_digest(sums: &str, name: &str) -> Option<String> {
    sums.lines().find_map(|l| {
        let (hex, file) = l.trim().split_once(char::is_whitespace)?;
        (file.trim().trim_start_matches('*') == name && hex.len() == 64 && hex.bytes().all(|c| c.is_ascii_hexdigit())).then(|| hex.to_ascii_lowercase())
    })
}

fn download(url: &str, to: &Path) -> Result<(), String> {
    if !url.starts_with("https://github.com/") && !url.starts_with("https://objects.githubusercontent.com/") {
        return Err(format!("Not a GitHub download: {url}"));
    }
    let out = crate::update::curl()
        .args(["--retry", "3", "--max-time", "300", "--output"])
        .arg(to)
        .arg(url)
        .stdin(Stdio::null())
        .output()
        .map_err(|e| format!("cannot run curl: {e}"))?;
    if !out.status.success() {
        let _ = fs::remove_file(to);
        return Err(format!("The download failed: {}", String::from_utf8_lossy(&out.stderr).trim()));
    }
    Ok(())
}

/// Unpacks the archive's TrinityCore/ folder into `stage` (which must not exist), refusing unsafe or oversized entries, then checks
/// that it is Trinity Core for this host. Returns the plugin version.
fn unpack(zip_path: &Path, stage: &Path) -> Result<String, String> {
    let f = fs::File::open(zip_path).map_err(|e| format!("cannot read {}: {e}", zip_path.display()))?;
    let mut zip = zip::ZipArchive::new(f).map_err(|e| format!("The Trinity archive cannot be read: {e}"))?;
    if zip.len() > MAX_ENTRIES {
        return Err("The Trinity archive has too many files.".into());
    }
    let mut total = 0u64;
    for i in 0..zip.len() {
        let mut e = zip.by_index(i).map_err(|e| format!("The Trinity archive cannot be read: {e}"))?;
        let raw = e.name().replace('\\', "/");
        let rel = Path::new(&raw);
        if raw.starts_with('/') || rel.components().any(|c| !matches!(c, Component::Normal(_))) {
            return Err(format!("The Trinity archive has an unsafe path: {raw}"));
        }
        let Ok(inner) = rel.strip_prefix(FOLDER) else { continue };
        if inner.as_os_str().is_empty() {
            continue;
        }
        let to = stage.join(inner);
        if e.is_dir() {
            fs::create_dir_all(&to).map_err(|e| e.to_string())?;
            continue;
        }
        if e.size() > MAX_ENTRY_BYTES {
            return Err(format!("The Trinity archive has an oversized file: {raw}"));
        }
        total += e.size();
        if total > MAX_TOTAL_BYTES {
            return Err("The Trinity archive is too large.".into());
        }
        if let Some(p) = to.parent() {
            fs::create_dir_all(p).map_err(|e| e.to_string())?;
        }
        let mut buf = Vec::with_capacity(e.size() as usize);
        (&mut e).take(MAX_ENTRY_BYTES + 1).read_to_end(&mut buf).map_err(|e| format!("The Trinity archive cannot be read: {e}"))?;
        if buf.len() as u64 > MAX_ENTRY_BYTES {
            return Err(format!("The Trinity archive has an oversized file: {raw}"));
        }
        fs::write(&to, &buf).map_err(|e| format!("cannot write {}: {e}", to.display()))?;
    }
    check_payload(stage)
}

fn check_payload(dir: &Path) -> Result<String, String> {
    if !dir.join("exefs").join(DLL).is_file() {
        return Err(format!("The Trinity archive has no {FOLDER}/exefs/{DLL}."));
    }
    let m = read_manifest(&dir.join("plugin.json")).ok_or("The Trinity archive has no readable plugin.json.")?;
    if m.id != PLUGIN_ID {
        return Err(format!("The archive's plugin.json is for {}, not Trinity Core.", m.id));
    }
    if !m.hosts.iter().any(|h| h == HOST_ID) {
        return Err(format!("This Trinity release does not list ObeliskChamber ({HOST_ID}) as a host."));
    }
    version_of(&m.version).ok_or("The archive's plugin.json has no version.")?;
    Ok(m.version)
}

fn now() -> u64 {
    SystemTime::now().duration_since(UNIX_EPOCH).map(|d| d.as_secs()).unwrap_or(0)
}

/// Puts a complete `stage` folder in place of the installed copy (or as mods/TrinityCore), keeping the folder's name (so a switched
/// off copy stays off) and the player's settings file. The previous folder goes to <mods>/../mods-removed/.
pub fn swap_in(mods: &Path, stage: &Path, version: &str) -> Result<String, String> {
    let installed = find_installed(mods);
    if let Some(have) = installed.as_ref().and_then(|i| i.version.as_deref()).and_then(version_of) {
        if have > version_of(version).unwrap_or_default() {
            return Err(format!("A newer Trinity Core ({}) is already installed.", installed.unwrap().version.unwrap_or_default()));
        }
    }
    let target = installed.as_ref().map(|i| i.dir.clone()).unwrap_or_else(|| mods.join(FOLDER));
    let mut backup = None;
    if target.exists() {
        if let Ok(s) = fs::read(target.join(SETTINGS)) {
            fs::write(stage.join(SETTINGS), s).map_err(|e| format!("cannot keep the Trinity settings: {e}"))?;
        }
        let removed = mods.parent().unwrap_or(mods).join("mods-removed");
        fs::create_dir_all(&removed).map_err(|e| format!("cannot create {}: {e}", removed.display()))?;
        let old = installed.as_ref().and_then(|i| i.version.clone()).unwrap_or_else(|| "unknown".into());
        let b = removed.join(format!("{FOLDER}-{old}-{}", now()));
        fs::rename(&target, &b).map_err(|e| format!("cannot move the old Trinity Core aside (is the game running?): {e}"))?;
        backup = Some(b);
    }
    if let Err(e) = fs::rename(stage, &target) {
        if let Some(b) = &backup {
            let _ = fs::rename(b, &target);
        }
        return Err(format!("cannot put the new Trinity Core in place: {e}"));
    }
    Ok(format!("Trinity Core {version} is installed. It loads at the next game start."))
}

/// Downloads, checks and installs `rel`. `work` is a scratch folder on the same drive as `mods` (the swap is a rename).
pub fn install_release(rel: &Release, mods: &Path, work: &Path) -> Result<String, String> {
    let _ = fs::remove_dir_all(work);
    fs::create_dir_all(work).map_err(|e| format!("cannot create {}: {e}", work.display()))?;
    let result = (|| {
        let sums_path = work.join(SUMS);
        download(&rel.sums_url, &sums_path)?;
        let sums = fs::read_to_string(&sums_path).map_err(|e| e.to_string())?;
        let want = listed_digest(&sums, &rel.asset_name).ok_or_else(|| format!("SHA256SUMS has no entry for {}.", rel.asset_name))?;
        if !rel.digest.is_empty() && rel.digest != want {
            return Err("GitHub's checksum and the release's SHA256SUMS disagree: not installing.".into());
        }
        let zip_path = work.join(&rel.asset_name);
        download(&rel.asset_url, &zip_path)?;
        if crate::update::sha256_file(&zip_path)? != want {
            return Err("The downloaded Trinity archive does not match its checksum: not installing.".into());
        }
        let stage = work.join(FOLDER);
        let version = unpack(&zip_path, &stage)?;
        fs::create_dir_all(mods).map_err(|e| format!("cannot create {}: {e}", mods.display()))?;
        swap_in(mods, &stage, &version)
    })();
    let _ = fs::remove_dir_all(work);
    result
}

#[cfg(test)]
mod tests {
    use super::*;

    fn tmp(tag: &str) -> PathBuf {
        let d = std::env::temp_dir().join(format!("oc_trinity_{tag}_{}", std::process::id()));
        let _ = fs::remove_dir_all(&d);
        fs::create_dir_all(&d).unwrap();
        d
    }

    fn manifest(version: &str) -> String {
        format!(r#"{{"schema":1,"id":"{PLUGIN_ID}","version":"{version}","hosts":["emblemweave","fefw-recomp","{HOST_ID}"]}}"#)
    }

    fn bundle(launcher: &Path, version: &str, dll: &[u8]) {
        let d = launcher.join("plugins").join(FOLDER);
        fs::create_dir_all(&d).unwrap();
        fs::write(d.join(DLL), dll).unwrap();
        fs::write(d.join("plugin.json"), manifest(version)).unwrap();
        fs::write(d.join("LICENSE"), "MIT").unwrap();
    }

    fn install(mods: &Path, folder: &str, version: &str, dll: &[u8]) {
        let d = mods.join(folder).join("exefs");
        fs::create_dir_all(&d).unwrap();
        fs::write(d.join(DLL), dll).unwrap();
        fs::write(mods.join(folder).join("plugin.json"), manifest(version)).unwrap();
    }

    #[test]
    fn folder_names() {
        for n in ["TrinityCore", "trinitycore", "-TrinityCore", "_TrinityCore", "03-TrinityCore", "-03-TrinityCore"] {
            assert!(is_trinity_folder(n), "{n}");
        }
        for n in ["TrinityCore2", "My-TrinityCore", "Trinity", "003-TrinityCore"] {
            assert!(!is_trinity_folder(n), "{n}");
        }
    }

    #[test]
    fn the_bundled_copy_is_installed_when_none_is() {
        let root = tmp("fresh");
        let (launcher, mods) = (root.join("launcher"), root.join("mods"));
        bundle(&launcher, "0.3.0", b"dll030");
        assert!(ensure_installed(&launcher, &mods).unwrap().is_some());
        assert_eq!(fs::read(mods.join(FOLDER).join("exefs").join(DLL)).unwrap(), b"dll030");
        let i = find_installed(&mods).unwrap();
        assert_eq!((i.enabled, i.version.as_deref()), (true, Some("0.3.0")));
        // a second run changes nothing
        assert!(ensure_installed(&launcher, &mods).unwrap().is_none());
        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn a_newer_installed_copy_is_never_downgraded() {
        let root = tmp("newer");
        let (launcher, mods) = (root.join("launcher"), root.join("mods"));
        bundle(&launcher, "0.3.0", b"dll030");
        install(&mods, FOLDER, "0.4.1", b"dll041");
        assert!(ensure_installed(&launcher, &mods).unwrap().is_none());
        assert_eq!(fs::read(mods.join(FOLDER).join("exefs").join(DLL)).unwrap(), b"dll041");
        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn a_switched_off_older_copy_is_updated_where_it_is_and_stays_off() {
        let root = tmp("off");
        let (launcher, mods) = (root.join("launcher"), root.join("mods"));
        bundle(&launcher, "0.3.0", b"dll030");
        install(&mods, "-TrinityCore", "0.2.0", b"dll020");
        fs::write(mods.join("-TrinityCore").join(SETTINGS), "x=1").unwrap();
        assert!(ensure_installed(&launcher, &mods).unwrap().is_some());
        assert!(!mods.join(FOLDER).exists(), "no second, enabled copy");
        assert_eq!(fs::read(mods.join("-TrinityCore").join("exefs").join(DLL)).unwrap(), b"dll030");
        assert_eq!(fs::read_to_string(mods.join("-TrinityCore").join(SETTINGS)).unwrap(), "x=1");
        assert!(!find_installed(&mods).unwrap().enabled);
        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn a_hand_placed_copy_without_a_manifest_is_left_alone() {
        let root = tmp("hand");
        let (launcher, mods) = (root.join("launcher"), root.join("mods"));
        bundle(&launcher, "0.3.0", b"dll030");
        fs::create_dir_all(mods.join(FOLDER).join("exefs")).unwrap();
        fs::write(mods.join(FOLDER).join("exefs").join(DLL), b"mine").unwrap();
        assert!(ensure_installed(&launcher, &mods).unwrap().is_none());
        assert_eq!(fs::read(mods.join(FOLDER).join("exefs").join(DLL)).unwrap(), b"mine");
        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn no_bundle_means_nothing_happens() {
        let root = tmp("none");
        assert!(ensure_installed(&root.join("launcher"), &root.join("mods")).unwrap().is_none());
        assert!(!root.join("mods").exists());
        let _ = fs::remove_dir_all(&root);
    }

    fn write_zip(path: &Path, entries: &[(&str, &[u8])]) {
        use std::io::Write;
        let f = fs::File::create(path).unwrap();
        let mut z = zip::ZipWriter::new(f);
        for (name, data) in entries {
            z.start_file(*name, zip::write::SimpleFileOptions::default()).unwrap();
            z.write_all(data).unwrap();
        }
        z.finish().unwrap();
    }

    #[test]
    fn an_update_swaps_the_folder_and_keeps_settings_and_name() {
        let root = tmp("swap");
        let mods = root.join("mods");
        install(&mods, "02-TrinityCore", "0.3.0", b"dll030");
        fs::write(mods.join("02-TrinityCore").join(SETTINGS), "keep").unwrap();
        let zip_path = root.join("t.zip");
        let m = manifest("0.4.0");
        write_zip(&zip_path, &[("TrinityCore/exefs/Trinity.dll", b"dll040"), ("TrinityCore/plugin.json", m.as_bytes()), ("TrinityCore/LICENSE", b"MIT")]);
        let stage = root.join("work").join(FOLDER);
        assert_eq!(unpack(&zip_path, &stage).unwrap(), "0.4.0");
        swap_in(&mods, &stage, "0.4.0").unwrap();
        let d = mods.join("02-TrinityCore");
        assert_eq!(fs::read(d.join("exefs").join(DLL)).unwrap(), b"dll040");
        assert_eq!(fs::read_to_string(d.join(SETTINGS)).unwrap(), "keep");
        assert!(!mods.join(FOLDER).exists());
        let removed: Vec<_> = fs::read_dir(root.join("mods-removed")).unwrap().flatten().collect();
        assert_eq!(removed.len(), 1);
        assert!(removed[0].path().join("exefs").join(DLL).is_file());
        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn an_older_release_does_not_replace_a_newer_install() {
        let root = tmp("older");
        let mods = root.join("mods");
        install(&mods, FOLDER, "0.5.0", b"dll050");
        let stage = root.join("stage");
        fs::create_dir_all(stage.join("exefs")).unwrap();
        fs::write(stage.join("exefs").join(DLL), b"dll040").unwrap();
        fs::write(stage.join("plugin.json"), manifest("0.4.0")).unwrap();
        assert!(swap_in(&mods, &stage, "0.4.0").is_err());
        assert_eq!(fs::read(mods.join(FOLDER).join("exefs").join(DLL)).unwrap(), b"dll050");
        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn unsafe_or_wrong_archives_are_refused() {
        let root = tmp("bad");
        let m = manifest("0.4.0");
        let cases: Vec<(&str, Vec<(&str, &[u8])>)> = vec![
            ("traversal", vec![("TrinityCore/../../evil.dll", b"x"), ("TrinityCore/plugin.json", m.as_bytes())]),
            ("no dll", vec![("TrinityCore/plugin.json", m.as_bytes())]),
            ("other plugin", vec![("TrinityCore/exefs/Trinity.dll", b"x"), ("TrinityCore/plugin.json", br#"{"id":"someone.else","version":"1.0.0","hosts":["obelisk-chamber"]}"#)]),
            ("not our host", vec![("TrinityCore/exefs/Trinity.dll", b"x"), ("TrinityCore/plugin.json", br#"{"id":"org.xion.trinity.core","version":"1.0.0","hosts":["emblemweave"]}"#)]),
        ];
        for (what, entries) in cases {
            let z = root.join(format!("{}.zip", what.replace(' ', "_")));
            write_zip(&z, &entries);
            let stage = root.join(format!("stage_{}", what.replace(' ', "_")));
            assert!(unpack(&z, &stage).is_err(), "{what}");
            assert!(!root.parent().unwrap().join("evil.dll").exists());
        }
        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn sums_and_release_parsing() {
        let sums = "ed4c7797f73d120bbf1cbf7c0f0f0757543b0e7dd2312b83184d0950b94e26a0  Trinity-v0.3.0-windows-x64.zip\n\
                    eef72e3daef381fd0681678f6e49f52591d9ac8084f16a957283029283cf8c39 *Trinity-v0.3.0-linux-x64.tar.gz\n";
        assert_eq!(listed_digest(sums, "Trinity-v0.3.0-windows-x64.zip").unwrap(), "ed4c7797f73d120bbf1cbf7c0f0f0757543b0e7dd2312b83184d0950b94e26a0");
        assert!(listed_digest(sums, "Trinity-v0.3.0-linux-x64.tar.gz").is_some());
        assert!(listed_digest(sums, "other.zip").is_none());
        let v = serde_json::json!({
            "tag_name": "v0.3.0", "html_url": "https://github.com/XiONDiGiTaL/Trinity/releases/tag/v0.3.0",
            "assets": [
                {"name": "Trinity-v0.3.0-linux-x64.tar.gz", "browser_download_url": "https://github.com/a/l"},
                {"name": "Trinity-v0.3.0-windows-x64.zip", "browser_download_url": "https://github.com/a/w", "size": 10, "digest": "sha256:ED4C"},
                {"name": "SHA256SUMS", "browser_download_url": "https://github.com/a/s"}
            ]
        });
        let r = release_of(&v).unwrap();
        assert_eq!((r.version.as_str(), r.asset_name.as_str(), r.asset_url.as_str(), r.digest.as_str()), ("0.3.0", "Trinity-v0.3.0-windows-x64.zip", "https://github.com/a/w", "ed4c"));
        assert!(release_of(&serde_json::json!({"tag_name": "v0.3.0", "assets": []})).is_err());
    }
}
