// SPDX-License-Identifier: GPL-3.0-or-later
//! Reads and edits the runtime's ini files in the run folder: ObeliskChamber.ini (every key: runtime/docs/CONFIG.md) and controls.ini (the
//! play-mode file the game writes on its first start). The key schema lives in the frontend; this side moves `section.key` values in
//! and out with the careful line editor in ini.rs, so comments and unknown keys survive.

use crate::ini::Ini;
use crate::setup::Paths;
use serde::{Deserialize, Serialize};
use std::collections::HashMap;
use std::fs;
use std::io::Write;
use std::path::{Path, PathBuf};

pub const GAME_INI: &str = "ObeliskChamber.ini";
/// The game's settings file before the project was renamed.
const OLD_GAME_INI: &str = "fefw.ini";

/// The game's settings file in a run folder. A folder that has only the old file (fefw.ini) gets a copy under the new name, its log
/// path renamed with it, so the player's settings carry over; the old file is left where it is. The game does the same at start.
pub fn game_ini(dir: &Path) -> PathBuf {
    let new = dir.join(GAME_INI);
    if !new.exists() {
        if let Ok(text) = fs::read_to_string(dir.join(OLD_GAME_INI)) {
            let _ = fs::write(&new, text.replace("fefw.log", "ObeliskChamber.log"));
        }
    }
    new
}
pub const CONTROLS_INI: &str = "controls.ini";

#[derive(Serialize)]
pub struct SettingsDump {
    pub game_dir: String,
    pub game_exists: bool,
    pub controls_exists: bool,
    pub game_version: Option<String>,
    pub native_hooks: Option<&'static str>,
    pub scene_env: HashMap<String, String>,
    pub game: HashMap<String, String>,
    pub controls: HashMap<String, String>,
}

#[derive(Deserialize)]
pub struct Edit {
    /// "game" (ObeliskChamber.ini) or "controls" (controls.ini)
    pub file: String,
    pub section: String,
    pub key: String,
    pub value: String,
    /// Drop the key instead of setting it, so the runtime default applies again (the Experimental tab's off; value is ignored).
    #[serde(default)]
    pub remove: bool,
}

fn load(path: &Path) -> Option<Ini> {
    let bytes = fs::read(path).ok()?;
    Some(Ini::parse(&String::from_utf8_lossy(&bytes)))
}

/// For a file about to be written back: a file that is not there is None, but a file that is there and cannot be read (locked by
/// an antivirus, a OneDrive file that is online only while offline) is an error, so it is never replaced by only the keys being set.
fn load_for_write(path: &Path) -> Result<Option<Ini>, String> {
    match fs::read(path) {
        Ok(bytes) => Ok(Some(Ini::parse(&String::from_utf8_lossy(&bytes)))),
        Err(e) if e.kind() == std::io::ErrorKind::NotFound => Ok(None),
        Err(e) => Err(format!("cannot read {}: {e}. Nothing was written: close any program using it, then try again.", path.display())),
    }
}

fn map_of(ini: &Option<Ini>) -> HashMap<String, String> {
    ini.as_ref().map(|i| i.all().into_iter().collect()).unwrap_or_default()
}

fn file_for(dir: &Path, which: &str) -> Result<PathBuf, String> {
    match which {
        "game" => Ok(game_ini(dir)),
        "controls" => Ok(dir.join(CONTROLS_INI)),
        other => Err(format!("unknown settings file '{other}'")),
    }
}

pub fn read(dir: &Path, game_version: Option<String>) -> Result<SettingsDump, String> {
    let game = load_for_write(&game_ini(dir))?;
    let controls = load_for_write(&dir.join(CONTROLS_INI))?;
    Ok(SettingsDump {
        game_dir: crate::dump::fwd(dir),
        game_version,
        native_hooks: None,
        scene_env: ["own_renderer", "own_glow_width", "reflections", "render"].into_iter().filter_map(|key| {
            let section = if matches!(key, "reflections" | "render") { "FEFW" } else { "GFX" };
            let value = std::env::var(format!("NXRT_{section}_{}", key.to_ascii_uppercase())).ok()?;
            (!value.is_empty()).then(|| (key.to_string(), value))
        }).collect(),
        game_exists: game.is_some(),
        controls_exists: controls.is_some(),
        game: map_of(&game),
        controls: map_of(&controls),
    })
}

/// A refusal is specific to the last program and version. Ignore older sessions after
/// Set up, including a mod swap, and do not infer a problem from a missing log line.
pub fn native_hooks(dir: &Path, exe: &Path, version: Option<&str>) -> Option<&'static str> {
    use std::io::Read;
    let version = version.filter(|v| matches!(*v, "131072" | "1.2.0"))?;
    let file = fs::File::open(dir.join("ObeliskChamber.log")).ok()?;
    if file.metadata().ok()?.modified().ok()? <= crate::setup::built_at(dir, exe)? {
        return None;
    }
    let mut bytes = Vec::new();
    file.take(256 * 1024).read_to_end(&mut bytes).ok()?;
    let log = String::from_utf8_lossy(&bytes);
    let mut lines = log.lines();
    let id = lines.find(|line| line.contains("main build ID: "))?;
    if !id.contains(&format!("({version})")) {
        return None;
    }
    for line in lines.take(8) {
        if line.ends_with("No Native hook record in this build") {
            return Some("noRecord");
        }
        if let Some((_, reason)) = line.split_once("Native renderer hooks unavailable: ") {
            return Some(match reason {
                "wrong record size" => "wrongRecordSize",
                "mod site conflict" => "modHook",
                "function changed" => "changedCode",
                _ => "unverified",
            });
        }
    }
    None
}

pub fn write_atomic(path: &Path, text: &str) -> Result<(), String> {
    if let Some(d) = path.parent() {
        fs::create_dir_all(d).map_err(|e| format!("cannot create {}: {}", d.display(), e))?;
    }
    let tmp = PathBuf::from(format!("{}.tmp", path.display()));
    // flushed to disk before the rename: without it, a power cut can leave the renamed file empty
    fs::File::create(&tmp)
        .and_then(|mut f| f.write_all(text.as_bytes()).and_then(|_| f.sync_all()))
        .map_err(|e| format!("cannot write {}: {}", tmp.display(), e))?;
    fs::rename(&tmp, path).map_err(|e| {
        let _ = fs::remove_file(&tmp);
        format!("cannot replace {}: {}", path.display(), e)
    })
}

/// Applies edits grouped per file. controls.ini is never created here: the game writes it with its factory bindings on first run.
pub fn apply(dir: &Path, edits: &[Edit]) -> Result<(), String> {
    for which in ["game", "controls"] {
        let mine: Vec<&Edit> = edits.iter().filter(|e| e.file == which).collect();
        if mine.is_empty() {
            continue;
        }
        let path = file_for(dir, which)?;
        let mut ini = match load_for_write(&path)? {
            Some(i) => i,
            None if which == "game" => Ini::empty(),
            None => return Err(format!("{CONTROLS_INI} does not exist yet. Start the game once so it creates it.")),
        };
        for e in mine {
            if e.remove {
                ini.remove(&e.section, &e.key);
            } else {
                ini.set(&e.section, &e.key, &e.value);
            }
        }
        write_atomic(&path, &ini.to_text())?;
    }
    Ok(())
}

/// The ini values setup owns: where the game code, the romfs, the dumped add-on content, the mods, the shader cache and the texture
/// cache are. With no dlc/ in the dump, [aoc] dir is empty: no add-on content.
fn owned(p: &Paths) -> Vec<(&'static str, &'static str, String)> {
    vec![
        ("fs", "exefs", crate::dump::game_path(&p.plain_exefs())),
        ("fs", "main", String::new()),
        ("fs", "romfs", crate::dump::game_path(&p.romfs)),
        ("fs", "romfs_patch", p.romfs_patch.as_deref().map(crate::dump::game_path).unwrap_or_default()),
        ("fs", "mods", crate::dump::game_path(&p.mods())),
        ("aoc", "dir", p.dlc.as_deref().map(crate::dump::game_path).unwrap_or_default()),
        ("nvn", "shader_cache", crate::dump::game_path(&p.spirv())),
        ("nvn", "bc7_cache", crate::dump::game_path(&p.bc7())),
    ]
}

/// The paths setup owns that lie inside the game folder, rewritten relative to it ("exefs", "mods", "shader_cache/spirv", and
/// "nup_dump/..." for an unpacked .nup), as [fs] save_dir already is. For `--prepare` (prepare.rs): RecompLauncher starts
/// ObeliskChamber.exe in the game folder without this launcher, and can move that folder (Manage > Move) without running the
/// setup step again, so absolute paths there would point at the old place. Paths outside the folder (a dump folder elsewhere) stay
/// as they are. The next setup check accepts either spelling of paths inside the game folder.
pub fn relative_play_paths(dir: &Path, p: &Paths) -> Result<(), String> {
    let path = game_ini(dir);
    let Some(mut ini) = load(&path) else { return Ok(()) };
    let prefix = format!("{}/", crate::dump::game_path(dir).trim_end_matches('/'));
    let mut changed = false;
    for (s, k, _) in owned(p) {
        let v = ini.get(s, k).unwrap_or_default().replace('\\', "/");
        let Some(rel) = v.strip_prefix(&prefix) else { continue };
        if rel.is_empty() {
            continue;
        }
        ini.set(s, k, rel);
        changed = true;
    }
    if changed {
        write_atomic(&path, &ini.to_text())?;
    }
    Ok(())
}

pub fn play_paths_ok(dir: &Path, p: &Paths) -> bool {
    let Some(ini) = load(&game_ini(dir)) else { return false };
    // Compare in the game's path syntax, including the Linux launcher's Z:/ mapping.
    let prefix = format!("{}/", crate::dump::game_path(dir).trim_end_matches('/'));
    owned(p).iter().all(|(s, k, v)| {
        let actual = ini.get(s, k).unwrap_or_default().replace('\\', "/");
        actual == *v || (!actual.is_empty() && v.strip_prefix(&prefix) == Some(actual.as_str()))
    })
}

/// The shipped language tables (`locales\*.ini`), from the package next to the launcher or from the checkout.
fn locale_sources(p: &Paths) -> Vec<PathBuf> {
    let mut out = Vec::new();
    if let Some(tools) = &p.package {
        if let Some(root) = tools.parent() {
            out.push(root.join("locales"));
        }
    }
    out.push(p.repo.join("locales"));
    out
}

/// Copies the language tables the package ships into the run folder, where fefw_rt.dll reads them (`locales\<lang>.ini` next to
/// the DLL). A table already there is left alone: it may be the player's own translation of that language. Only `.ini` files are
/// copied, and only the ones the run folder does not have yet.
pub fn install_locales(dir: &Path, p: &Paths) {
    let target = dir.join("locales");
    let mut record = crate::update::shipped_read(&target);
    let mut recorded = false;
    for src in locale_sources(p) {
        let Ok(rd) = fs::read_dir(&src) else { continue };
        for e in rd.flatten() {
            let from = e.path();
            let is_ini = from.extension().and_then(|x| x.to_str()).is_some_and(|x| x.eq_ignore_ascii_case("ini"));
            if !is_ini || !from.is_file() {
                continue;
            }
            let Some(name) = from.file_name() else { continue };
            let to = target.join(name);
            let Ok(hash) = crate::update::sha256_file(&from) else { continue };
            if to.exists() {
                // the player's own copy stays; one this put there (locales/.shipped, update.rs) gives way to a newer shipped table
                let same = fs::canonicalize(&from).ok().is_some_and(|f| fs::canonicalize(&to).ok() == Some(f));
                if same || !crate::update::shipped_replaceable(&to, &record, &hash) {
                    continue;
                }
            }
            let _ = fs::create_dir_all(&target);
            match fs::copy(&from, &to) {
                Ok(_) => {
                    record.insert(name.to_string_lossy().to_ascii_lowercase(), hash);
                    recorded = true;
                }
                Err(e) => eprintln!("[locales] could not copy {} to {}: {e}", from.display(), to.display()),
            }
        }
    }
    if recorded {
        crate::update::shipped_write(&target, &record);
    }
}

/// Writes ObeliskChamber.ini's paths (kept: every other key, and a save folder the player chose). Used by setup and before every Play.
pub fn ensure_play_paths(dir: &Path, p: &Paths) -> Result<(), String> {
    ensure_play_paths_on(dir, p, crate::handheld::is_handheld)
}

/// The Handheld graphics preset: the same values as runtime/games/ObeliskChamber/ObeliskChamber_presets.h and src/pages/settings.js PRESETS.
const HANDHELD_PRESET: [(&str, &str); 7] = [
    ("render_ratio", "handheld"),
    ("shadow_size", "0"),
    ("quality", "handheld"),
    ("reflections", "reduced"),
    ("ambient_occlusion", "0"),
    ("crowd_detail", "full"),
    ("scenery_detail", "reduced"),
];

fn ensure_play_paths_on(dir: &Path, p: &Paths, is_handheld: impl Fn() -> bool) -> Result<(), String> {
    let path = game_ini(dir);
    let new = !path.exists();
    let mut ini = load_for_write(&path)?.unwrap_or_else(|| {
        Ini::parse(&format!("; ObeliskChamber.ini: settings of {}. Every key is described in runtime/docs/CONFIG.md. The launcher writes [fs], [aoc] and [nvn] paths.\n", crate::GAME))
    });
    // never set up: no file, or one that Settings (or a language change) made before the first Set up
    let first = ini.get("fs", "exefs").is_none();
    let mut changed = new;
    let _ = fs::create_dir_all(p.mods());
    install_locales(dir, p);
    for (s, k, v) in owned(p) {
        if ini.get(s, k).unwrap_or_default().replace('\\', "/") != v {
            ini.set(s, k, &v);
            changed = true;
        }
    }
    if ini.get("fs", "save_dir").unwrap_or_default().trim().is_empty() {
        let _ = fs::create_dir_all(dir.join("save"));
        ini.set("fs", "save_dir", "save"); // relative to the run folder
        changed = true;
    }
    if new {
        // a first ini: the log next to it, the built-in temporal upscaler, the game's own frame rate
        ini.set("log", "path", "ObeliskChamber.log");
        ini.set("log", "level", "info");
        ini.set("boot", "gfx", "window");
        ini.set("dlss", "upscaler", "taau");
        ini.set("fefw", "fps60", "0");
    }
    if first && ini.get("fefw", "output").is_none() {
        // the picture at the size of the display the game starts on, read by the runtime at each start (a docked handheld gets the
        // big screen's). A smaller default on a small screen is the idea of fefw-recomp #159 (metrist38)
        ini.set("fefw", "output", "screen");
        changed = true;
    }
    // a handheld PC starts on the Handheld preset, unless the player already chose any of its settings. [host] handheld decides as in the runtime
    let forced = match ini.get("host", "handheld").unwrap_or_default().trim().to_ascii_lowercase().as_str() {
        "1" | "on" | "true" | "yes" => Some(true),
        "0" | "off" | "false" | "no" => Some(false),
        _ => None,
    };
    if first && HANDHELD_PRESET.iter().all(|(k, _)| ini.get("fefw", k).is_none()) && forced.unwrap_or_else(&is_handheld) {
        for (k, v) in HANDHELD_PRESET {
            ini.set("fefw", k, v);
        }
        changed = true;
    }
    if changed {
        write_atomic(&path, &ini.to_text())?;
    }
    Ok(())
}

/// The GPU the game last ran on, from the runtime's ObeliskChamber_gpu.json (runtime/src/diag/experimental.cpp, `[fs] gpu_status`).
/// The Experimental tab greys out rows meant for another vendor with it. None before the first run or when the file is off or bad.
pub const GPU_FILE: &str = "ObeliskChamber_gpu.json";

#[derive(Serialize, Deserialize, Debug, PartialEq)]
pub struct GpuStatus {
    /// "nvidia", "amd", "intel" or "other"
    pub vendor: String,
    #[serde(default)]
    pub name: String,
}

/// `dirs`: where to look, first match wins (the run folder, then the folder of the exe the launcher starts: they differ in a source install).
pub fn gpu_status(dirs: &[&Path]) -> Option<GpuStatus> {
    dirs.iter().find_map(|d| gpu_status_in(d))
}

fn gpu_status_in(game_dir: &Path) -> Option<GpuStatus> {
    let bytes = fs::read(game_dir.join(GPU_FILE)).ok()?;
    if bytes.len() > 64 * 1024 {
        return None;
    }
    let s: GpuStatus = serde_json::from_slice(&bytes).ok()?;
    matches!(s.vendor.as_str(), "nvidia" | "amd" | "intel" | "other").then_some(s)
}

#[cfg(test)]
mod tests {

    #[test]
    fn only_a_first_set_up_picks_the_screen_as_output() {
        let root = std::env::temp_dir().join(format!("oc_firstoutput_{}", std::process::id()));
        let _ = fs::remove_dir_all(&root);
        for (name, before, want) in [
            ("fresh", None, Some("screen")),
            ("language_first", Some("[boot]\nlanguage = en\n"), Some("screen")),
            ("chosen_first", Some("[fefw]\noutput = 1080p\n"), Some("1080p")),
            ("installed", Some("[fs]\nexefs = exefs\n[fefw]\noutput = console\n"), Some("console")),
            ("installed_no_key", Some("[fs]\nexefs = exefs\n"), None),
        ] {
            let dir = root.join(name);
            fs::create_dir_all(&dir).unwrap();
            if let Some(text) = before {
                fs::write(game_ini(&dir), text).unwrap();
            }
            ensure_play_paths(&dir, &paths_with(&dir, &dir)).unwrap();
            assert_eq!(load(&game_ini(&dir)).unwrap().get("fefw", "output").as_deref(), want, "{name}");
        }
        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn a_first_set_up_on_a_handheld_picks_the_handheld_preset() {
        let root = std::env::temp_dir().join(format!("oc_handheld_{}", std::process::id()));
        let _ = fs::remove_dir_all(&root);
        for (name, before, handheld, want) in [
            ("fresh", None, true, Some("handheld")),
            ("desktop", None, false, None),
            ("language_first", Some("[boot]\nlanguage = en\n"), true, Some("handheld")),
            ("chosen_first", Some("[fefw]\nshadow_size = 2048\n"), true, None),
            ("installed", Some("[fs]\nexefs = exefs\n"), true, None),
            ("forced_off", Some("[host]\nhandheld = off\n"), true, None),
            ("forced_on", Some("[host]\nhandheld = on\n"), false, Some("handheld")),
        ] {
            let dir = root.join(name);
            fs::create_dir_all(&dir).unwrap();
            if let Some(text) = before {
                fs::write(game_ini(&dir), text).unwrap();
            }
            ensure_play_paths_on(&dir, &paths_with(&dir, &dir), || handheld).unwrap();
            let ini = load(&game_ini(&dir)).unwrap();
            assert_eq!(ini.get("fefw", "render_ratio").as_deref(), want, "{name}");
            if want.is_some() {
                for (k, v) in HANDHELD_PRESET {
                    assert_eq!(ini.get("fefw", k).as_deref(), Some(v), "{name}: {k}");
                }
            }
        }
        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn prepare_writes_the_paths_inside_the_game_folder_relative() {
        let dir = std::env::temp_dir().join(format!("oc_relpaths_{}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        fs::create_dir_all(&dir).unwrap();
        let elsewhere = std::env::temp_dir().join("oc_relpaths_dump");
        let p = Paths {
            repo: dir.clone(),
            exefs: elsewhere.join("exefs"),
            base_exefs: None,
            romfs: dir.join("nup_dump").join("base").join("romfs"),
            romfs_patch: None,
            build: String::new(),
            dlc: Some(elsewhere.join("dlc")),
            game_dir: dir.clone(),
            package: Some(dir.join("tools")),
            lighting_edit: false,
        };
        ensure_play_paths(&dir, &p).unwrap();
        let text = fs::read_to_string(game_ini(&dir)).unwrap();
        assert!(text.contains(&format!("settings of {}.", crate::GAME)));
        relative_play_paths(&dir, &p).unwrap();
        assert!(play_paths_ok(&dir, &p), "repeating --prepare must recognize its own relative paths");
        let ini = load(&game_ini(&dir)).unwrap();
        assert_eq!(ini.get("fs", "exefs").unwrap_or_default(), "exefs");
        assert_eq!(ini.get("fefw", "output").unwrap_or_default(), "screen");
        assert_eq!(ini.get("fs", "romfs").unwrap_or_default(), "nup_dump/base/romfs");
        assert_eq!(ini.get("fs", "mods").unwrap_or_default(), "mods");
        assert_eq!(ini.get("nvn", "shader_cache").unwrap_or_default(), "shader_cache/spirv");
        assert_eq!(ini.get("nvn", "bc7_cache").unwrap_or_default(), "shader_cache/bc7");
        assert_eq!(ini.get("fs", "save_dir").unwrap_or_default(), "save");
        // outside the game folder: left absolute
        assert_eq!(ini.get("aoc", "dir").unwrap_or_default(), crate::dump::game_path(&elsewhere.join("dlc")));
        let mut changed = p;
        changed.romfs = elsewhere.join("romfs");
        assert!(!play_paths_ok(&dir, &changed), "changing the dump still requires setup");
        let _ = fs::remove_dir_all(&dir);
    }
    use super::*;

    fn tmp(name: &str) -> PathBuf {
        let d = std::env::temp_dir().join(format!("fefw-loc-{}-{name}", std::process::id()));
        let _ = fs::remove_dir_all(&d);
        fs::create_dir_all(&d).unwrap();
        d
    }

    fn paths_with(repo: &Path, game: &Path) -> Paths {
        Paths {
            repo: repo.to_path_buf(),
            exefs: repo.join("exefs"),
            base_exefs: None,
            romfs: repo.join("romfs"),
            romfs_patch: None,
            build: String::new(),
            dlc: None,
            game_dir: game.to_path_buf(),
            package: None,
            lighting_edit: false,
        }
    }

    #[test]
    fn install_locales_copies_the_shipped_tables_only_once() {
        let repo = tmp("repo");
        let game = tmp("game");
        fs::create_dir_all(repo.join("locales")).unwrap();
        fs::write(repo.join("locales").join("zh.ini"), "shipped zh").unwrap();
        fs::write(repo.join("locales").join("README.md"), "docs").unwrap();
        let p = paths_with(&repo, &game);

        install_locales(&game, &p);
        assert_eq!(fs::read_to_string(game.join("locales").join("zh.ini")).unwrap(), "shipped zh");
        assert!(!game.join("locales").join("README.md").exists(), "only the tables are copied");

        // a newer shipped table replaces the copy this put there (recorded in locales/.shipped)
        fs::write(repo.join("locales").join("zh.ini"), "shipped zh, newer").unwrap();
        install_locales(&game, &p);
        assert_eq!(fs::read_to_string(game.join("locales").join("zh.ini")).unwrap(), "shipped zh, newer");

        // the player's own copy is never replaced by a later run, nor by a newer shipped table
        fs::write(game.join("locales").join("zh.ini"), "the player's own").unwrap();
        install_locales(&game, &p);
        assert_eq!(fs::read_to_string(game.join("locales").join("zh.ini")).unwrap(), "the player's own");
        fs::write(repo.join("locales").join("zh.ini"), "shipped zh, newest").unwrap();
        install_locales(&game, &p);
        assert_eq!(fs::read_to_string(game.join("locales").join("zh.ini")).unwrap(), "the player's own");
    }

    #[test]
    fn native_hooks_follow_the_built_version() {
        let d = tmp("hooks");
        let exe = d.join("program");
        let log = d.join("ObeliskChamber.log");
        let write = |version, result| {
            fs::write(&log, format!("[boot] main build ID: id ({version})\n[boot] {result}\n")).unwrap();
        };
        fs::write(&exe, []).unwrap();
        fs::OpenOptions::new().write(true).open(&exe).unwrap().set_modified(std::time::UNIX_EPOCH).unwrap();
        write("131072", "No Native hook record in this build");
        assert_eq!(native_hooks(&d, &exe, Some("131072")), Some("noRecord"));
        write("1.2.0", "No Native hook record in this build");
        assert_eq!(native_hooks(&d, &exe, Some("1.2.0")), Some("noRecord"));
        assert_eq!(native_hooks(&d, &exe, Some("131072")), None);
        write("131072", "Native renderer hooks unavailable: wrong record size");
        assert_eq!(native_hooks(&d, &exe, Some("131072")), Some("wrongRecordSize"));
        write("131072", "Native renderer hooks unavailable: mod hook");
        assert_eq!(native_hooks(&d, &exe, Some("131072")), Some("unverified"));
        write("131072", "Native renderer hooks unavailable: mod site conflict");
        assert_eq!(native_hooks(&d, &exe, Some("131072")), Some("modHook"));
        fs::OpenOptions::new().write(true).open(&log).unwrap().set_modified(std::time::UNIX_EPOCH).unwrap();
        assert_eq!(native_hooks(&d, &exe, Some("131072")), None);
        fs::remove_dir_all(d).unwrap();
    }

    #[test]
    fn missing_settings_are_optional_but_read_errors_are_reported() {
        let d = tmp("read-error");
        assert!(read(&d, None).is_ok());
        fs::create_dir(d.join(CONTROLS_INI)).unwrap();
        assert!(read(&d, None).err().unwrap().contains(CONTROLS_INI));
        fs::remove_dir_all(d).unwrap();
    }

    #[test]
    fn scene_choices_keep_developer_overrides_and_other_settings() {
        let d = tmp("scene");
        fs::write(d.join(GAME_INI), "[gfx]\nown_renderer_only = 0\nown_renderer_uncalled = 0\n[fefw]\nreflections = reduced\n").unwrap();
        let edit = |key: &str, value: &str| Edit {
            file: "game".into(), section: "gfx".into(), key: key.into(), value: value.into(), remove: false,
        };
        apply(&d, &[edit("own_renderer", "1"), edit("own_glow_width", "picture")]).unwrap();
        let result = read(&d, Some("131072".into())).unwrap();
        assert_eq!(result.game["gfx.own_renderer"], "1");
        assert_eq!(result.game["gfx.own_glow_width"], "picture");
        assert_eq!(result.game["gfx.own_renderer_only"], "0");
        assert_eq!(result.game["gfx.own_renderer_uncalled"], "0");
        assert_eq!(result.game["fefw.reflections"], "reduced");
        assert!(!result.controls_exists);
        fs::remove_dir_all(d).unwrap();
    }

    #[test]
    fn an_unreadable_ini_is_not_replaced() {
        let d = tmp("unreadable");
        // a folder where the ini should be: it exists but cannot be read as a file
        fs::create_dir_all(d.join(GAME_INI)).unwrap();
        let edits = [Edit { file: "game".into(), section: "fefw".into(), key: "output".into(), value: "1080p".into(), remove: false }];
        assert!(apply(&d, &edits).is_err());
        assert!(d.join(GAME_INI).is_dir());
        let _ = fs::remove_dir_all(&d);
    }

    #[test]
    fn gpu_status_reads_the_runtime_file() {
        let d = tmp("gpu");
        assert_eq!(gpu_status(&[&d]), None);
        fs::write(d.join(GPU_FILE), "{\n  \"version\": 1,\n  \"vendor\": \"amd\",\n  \"vendor_id\": \"0x1002\",\n  \"name\": \"AMD Radeon RX 6600\"\n}\n").unwrap();
        assert_eq!(gpu_status(&[&d]), Some(GpuStatus { vendor: "amd".into(), name: "AMD Radeon RX 6600".into() }));
        fs::write(d.join(GPU_FILE), "{\"vendor\": \"voodoo\"}").unwrap();
        assert_eq!(gpu_status(&[&d]), None);
        fs::write(d.join(GPU_FILE), "not json").unwrap();
        assert_eq!(gpu_status(&[&d]), None);
        let _ = fs::remove_dir_all(&d);
    }

    #[test]
    fn remove_edit_drops_the_key() {
        let d = tmp("remove");
        fs::write(d.join(GAME_INI), "[nvn]\r\nshadow_lean = true\r\nkeep = 1\r\n").unwrap();
        let e = |remove| Edit { file: "game".into(), section: "nvn".into(), key: "shadow_lean".into(), value: "true".into(), remove };
        apply(&d, &[e(true)]).unwrap();
        assert_eq!(fs::read_to_string(d.join(GAME_INI)).unwrap(), "[nvn]\r\nkeep = 1\r\n");
        apply(&d, &[e(false)]).unwrap();
        assert_eq!(load(&d.join(GAME_INI)).unwrap().get("nvn", "shadow_lean").as_deref(), Some("true"));
        let _ = fs::remove_dir_all(&d);
    }
}
