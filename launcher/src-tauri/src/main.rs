// SPDX-License-Identifier: GPL-3.0-or-later
//! Launcher for the fefw recomp (ObeliskChamber.exe). It works on a checkout of this repository: it reads the player's own dump, runs the
//! repository's own lift and build scripts on this PC, writes ObeliskChamber.ini in a run folder and starts the game. It ships no game files.
#![cfg_attr(not(debug_assertions), windows_subsystem = "windows")]

mod cpu;
mod diag;
mod diskspace;
mod dump;
mod handheld;
mod http;
mod ini;
mod layout;
mod locale;
mod mod_browse;
mod mod_install;
mod mods;
mod native;
mod nup;
mod pipelines;
mod play;
mod preflight;
mod prepare;
mod saves;
mod settings;
mod setup;
mod steam;
mod trinity;
mod update;
#[cfg(windows)]
mod webview2;

use serde::{Deserialize, Serialize};
use std::fs;
use std::path::{Path, PathBuf};
use std::sync::atomic::Ordering;
use std::sync::Arc;
use tauri::Emitter;
use tauri::{AppHandle, Manager, State};
use tauri_plugin_dialog::DialogExt;

// Selected by the package build. Missing files must never switch a player to another target.
const NATIVE: bool = cfg!(all(target_os = "linux", feature = "native-linux"));
const GAME: &str = if NATIVE { "ObeliskChamber" } else { "ObeliskChamber.exe" };
const EXE_GONE: &str = "ObeliskChamber.exe was built but is no longer there. An antivirus may have removed it (it is built on this PC, so it is not signed): restore it from the antivirus's quarantine and allow the game's folder, or open Setup and press Set up to build it again.";

/// The launcher's own options, in the user's app config folder.
#[derive(Serialize, Deserialize, Clone, Default)]
#[serde(default)]
struct Config {
    /// The repository checkout. Empty: found from the launcher's own location.
    repo_dir: String,
    /// The dump folder the player picked (exefs/ and romfs/, or base/, updates/ and patch/).
    dump_dir: String,
    /// The base game files for a patch dump of an update (dump.rs): a dump of another supported version whose sdk, subsdk0-2, rtld and
    /// romfs the update is laid over. Empty: looked for beside the dump and in the install's nup_dump.
    base_dump_dir: String,
    /// The version to set up when the dump folder holds more than one (main's build ID). Empty: the newest.
    game_build: String,
    /// Where ObeliskChamber.ini, controls.ini, the log and the saves live. Empty: <repo>/work/play.
    game_dir: String,
    /// Build processes. 0: automatic, with a memory limit on native Linux.
    jobs: u32,
    minimize_on_play: bool,
    /// do not ask GitHub for a newer release when the launcher starts
    skip_update_check: bool,
    /// Linux: the command that starts ObeliskChamber.exe (Wine or Proton, e.g. `umu-run` or `wine`). Empty: Steam's own Proton if it is
    /// installed, else umu-run, else wine. Unused on Windows.
    runner: String,
    /// The launcher's own interface language ("en", "zh", or the code of a language pack in locales/). Empty: English.
    lang: String,
    /// Use the Nintendo face button layout in launcher menus only.
    nintendo_buttons: bool,
    /// Draw the launcher with the game's own menu art, read from the dump when the launcher starts (read_game_layout).
    game_art: bool,
    /// "Build pipelines before play" (pipelines.rs, S1): Play first builds the recorded pipelines when a build is due. Off unless ticked.
    build_pipelines: bool,
    /// The graphics drivers the last pipeline build that ended ran with (pipelines::driver_fingerprint; Windows only). Kept after a build
    /// that failed too, so a failing build is not started again at every Play until something changes.
    pipelines_driver: String,
    /// pipelines::log_stamp of the ObeliskChamber.log a build was last started for (one build per cold session).
    pipelines_cold_log: u64,
    /// The Mods page's Browse tab (mod_browse.rs: GameBanana, on the player's request). Off unless ticked.
    mods_browse: bool,
    /// An https URL of a curated mod list (index.json in the format of metrist38/fefw-mods) shown first in Browse. Empty: none.
    mods_registry: String,
    /// No automatic save backups before Play (saves.rs). Off, so backups are made, unless the player turns them off.
    no_save_backups: bool,
    /// The player has confirmed once that experimental features (Settings > Experimental) are untested and off by default.
    experimental_ack: bool,
}

fn config_path(app: &AppHandle) -> Result<PathBuf, String> {
    if NATIVE {
        return Ok(native::data_dir().join(native::CONFIG));
    }
    let dir = app.path().app_config_dir().map_err(|e| e.to_string())?;
    fs::create_dir_all(&dir).map_err(|e| format!("cannot create {}: {}", dir.display(), e))?;
    Ok(dir.join("launcher.json"))
}

fn load_config(app: &AppHandle) -> Config {
    config_path(app).ok().and_then(|p| read_config(&p).ok()).unwrap_or_default()
}

fn create_recovery(path: &Path, write: impl FnOnce(&mut fs::File) -> std::io::Result<()>) -> std::io::Result<()> {
    let mut file = fs::File::create_new(path)?;
    let result = write(&mut file);
    if result.is_err() {
        drop(file);
        let _ = fs::remove_file(path);
    }
    result
}

/// launcher.json, or the defaults when there is none. A file that does not parse is kept as launcher.json.bad before the defaults stand
/// in for it, since the next save writes over it. An error (the file cannot be read, or not be kept) means: do not write it now.
fn read_config(path: &Path) -> Result<Config, String> {
    let bytes = match fs::read(path) {
        Ok(b) => b,
        Err(e) if e.kind() == std::io::ErrorKind::NotFound => return Ok(Config::default()),
        Err(e) => return Err(format!("cannot read {}: {e}", path.display())),
    };
    match serde_json::from_slice(bytes.strip_prefix(b"\xEF\xBB\xBF").unwrap_or(&bytes)) {
        Ok(c) => Ok(c),
        Err(_) => {
            use std::io::Write;
            for n in 1..=9 {
                let bad = path.with_extension(if n == 1 { "json.bad".to_string() } else { format!("json.bad{n}") });
                match create_recovery(&bad, |file| file.write_all(&bytes).and_then(|_| file.sync_all())) {
                    Ok(()) => return Ok(Config::default()),
                    Err(e) if e.kind() == std::io::ErrorKind::AlreadyExists => {
                        if fs::read(&bad).is_ok_and(|old| old == bytes) {
                            return Ok(Config::default());
                        }
                    }
                    Err(e) => return Err(format!("cannot keep {}: {e}", bad.display())),
                }
            }
            Err(format!("Cannot keep another recovery copy of {}. If .bad through .bad9 are full, move one aside and try again.", path.display()))
        }
    }
}

fn exe_dir() -> PathBuf {
    // an AppImage runs from a temporary mount: the package is the folder the .AppImage file is in
    #[cfg(target_os = "linux")]
    if let Some(d) = std::env::var_os("APPIMAGE").map(PathBuf::from).and_then(|p| p.parent().map(|d| d.to_path_buf())) {
        return d;
    }
    // RecompLauncher never runs an AppImage: it unpacks it into the game's folder (the package) and starts its AppRun with APPDIR set
    // to that folder and no APPIMAGE, so the launcher program itself is in usr/bin below the package
    #[cfg(target_os = "linux")]
    if let Some(d) = unpacked_package(std::env::var_os("APPIMAGE").is_some_and(|a| !a.is_empty()), std::env::var_os("APPDIR").map(PathBuf::from)) {
        return d;
    }
    std::env::current_exe().ok().and_then(|p| p.parent().map(|d| d.to_path_buf())).unwrap_or_else(|| PathBuf::from("."))
}

/// The package folder of an AppImage unpacked by RecompLauncher: APPDIR without APPIMAGE, when APPDIR holds the release package
/// (tools/build/fefw_build.py). An AppImage run as usual (APPIMAGE set) or one unpacked by hand elsewhere gives None.
#[cfg(target_os = "linux")]
fn unpacked_package(appimage: bool, appdir: Option<PathBuf>) -> Option<PathBuf> {
    let d = appdir.filter(|d| !appimage && !d.as_os_str().is_empty())?;
    d.join("tools").join("build").join("fefw_build.py").is_file().then_some(d)
}

/// True when RecompLauncher started this launcher (it sets RECOMPLAUNCHER=1 for every program it starts). It installs and updates
/// the release itself, so the launcher's own update check and update stay off then (its docs/DEVELOPERS.md, "Where your game writes").
fn under_recomplauncher() -> bool {
    std::env::var("RECOMPLAUNCHER").is_ok_and(|v| v.trim() == "1")
}

/// The release package's tools/ folder, when the launcher runs from the release zip (tools/build/fefw_build.py next to it).
fn package_tools() -> Option<PathBuf> {
    let t = exe_dir().join("tools");
    t.join("build").join("fefw_build.py").is_file().then_some(t)
}

fn is_repo(dir: &Path) -> bool {
    dir.join("recomp").join("games").join("fefw").join("config.py").is_file() && dir.join("runtime").join("CMakeLists.txt").is_file()
}

/// The checkout the launcher runs in: the configured one, else the first parent of the launcher's exe that is one.
fn repo_of(cfg: &Config) -> Option<PathBuf> {
    if NATIVE {
        return package_tools().map(|_| native::data_dir());
    }
    if package_tools().is_some() {
        // the release package: the install folder plays the checkout's part
        return Some(if cfg.game_dir.trim().is_empty() { exe_dir() } else { PathBuf::from(cfg.game_dir.trim()) });
    }
    if !cfg.repo_dir.trim().is_empty() {
        let p = PathBuf::from(cfg.repo_dir.trim());
        return is_repo(&p).then_some(p);
    }
    let exe = std::env::current_exe().ok()?;
    exe.ancestors().skip(1).take(8).find(|d| is_repo(d)).map(|d| d.to_path_buf())
}

fn game_dir_of(cfg: &Config, repo: &Path) -> PathBuf {
    if NATIVE {
        return repo.to_path_buf();
    }
    if cfg.game_dir.trim().is_empty() {
        if package_tools().is_some() {
            return exe_dir();
        }
        repo.join("work").join("play")
    } else {
        PathBuf::from(cfg.game_dir.trim())
    }
}

// The OS releases this lock even on a crash. Never unlink the file.
// Acquire before the mods mutex and keep through the worker's last write.
type Lease = Option<fs::File>;

fn lock_optional(error: &std::io::Error, playing: bool) -> bool {
    use std::io::ErrorKind::*;
    #[cfg(unix)]
    if error.raw_os_error() == Some(libc::ENOLCK) { return true; }
    error.kind() == Unsupported || (playing && matches!(error.kind(), PermissionDenied | ReadOnlyFilesystem))
}

fn reserve_folder(dir: &Path, playing: bool) -> Result<Lease, String> {
    let open = || {
        if !playing { fs::create_dir_all(dir)?; }
        fs::OpenOptions::new().read(true).write(true).create(true).truncate(false).open(dir.join(".launcher.lock"))
    };
    let file = match open() {
        Ok(file) => file,
        Err(e) if lock_optional(&e, playing) => return Ok(None),
        Err(e) => return Err(format!("Cannot use {}: {e}", dir.display())),
    };
    match file.try_lock() {
        Ok(()) => Ok(Some(file)),
        Err(std::fs::TryLockError::WouldBlock) => Err("Wait until the other operation in this game folder has finished, then try again.".into()),
        Err(std::fs::TryLockError::Error(e)) if lock_optional(&e, playing) => Ok(None),
        Err(e) => Err(format!("Cannot lock {}: {e}", dir.display())),
    }
}

fn reserve(dir: &Path) -> Result<Lease, String> {
    reserve_folder(dir, false)
}

fn reserve_change(app: &AppHandle, check: impl Fn() -> Result<(), String>) -> Result<Lease, String> {
    check()?;
    let lease = reserve_game(&load_config(app))?;
    check()?;
    Ok(lease)
}

fn reserve_play(dir: &Path, running: bool) -> Result<Lease, String> {
    if running {
        return Err(if cfg!(windows) {
            format!("{GAME} is still running. Close it, or end it in Task Manager, then try again.")
        } else {
            format!("{GAME} is still running. Close it, then try again.")
        });
    }
    reserve_folder(dir, true)
}

fn reserve_game(cfg: &Config) -> Result<Lease, String> {
    reserve(&game_dir_of(cfg, &need_repo(cfg)?))
}

/// Where a .nup is unpacked: `nup_dump` in the install folder of the release package, `<repo>/game/nup_dump` in a checkout.
fn nup_dir(cfg: &Config) -> Result<PathBuf, String> {
    let repo = need_repo(cfg)?;
    let package = package_tools();
    // Both import_nup and --prepare can replace a previous unpack before Setup's preflight.
    if NATIVE {
        native::check_install(&repo, package.as_deref())?;
    }
    Ok(if package.is_some() { game_dir_of(cfg, &repo).join("nup_dump") } else { repo.join("game").join("nup_dump") })
}

fn need_repo(cfg: &Config) -> Result<PathBuf, String> {
    repo_of(cfg).ok_or_else(|| "The repository was not found. Build the launcher inside a checkout of this project, or set the repository folder in Settings.".to_string())
}

/// Setup's paths from the configuration, when the dump is usable.
fn paths(cfg: &Config) -> Result<setup::Paths, String> {
    let repo = need_repo(cfg)?;
    let report = scan_dump(cfg, &cfg.dump_dir, &repo);
    let chosen = report.chosen.ok_or_else(|| {
        if cfg.dump_dir.trim().is_empty() { "Choose your game files first.".to_string() } else { format!("The game files at {} are not usable: {}", cfg.dump_dir, report.errors.join(" ")) }
    })?;
    let game_dir = game_dir_of(cfg, &repo);
    // a patch dump: the update's main with the base's other modules, the base's romfs with the update's files over it
    let (base_exefs, romfs, romfs_patch) = match &chosen.base {
        Some(b) => (Some(PathBuf::from(&b.exefs)), PathBuf::from(&b.romfs), Some(PathBuf::from(&chosen.romfs))),
        None => (None, PathBuf::from(&chosen.romfs), None),
    };
    Ok(setup::Paths {
        repo,
        exefs: PathBuf::from(chosen.exefs),
        base_exefs,
        romfs,
        romfs_patch,
        build: chosen.build.unwrap_or_default(),
        dlc: report.dlc_dir.map(PathBuf::from),
        game_dir,
        package: package_tools(),
        // the edited lighting shader is made for every player (it was a Set up box, off by default, until its A/B: desktop 4K +2.4% mean
        // fps, +6% 1% low, the pictures the same by eye); the game uses it on NVIDIA only by default ([nvn] edited_shaders = auto), false goes back
        lighting_edit: true,
    })
}

/// The supported builds of main, oldest first: the package's dump_hashes.json, else the checkout's recomp/games/fefw/config.py.
fn builds_of(repo: &Path) -> Vec<(String, String)> {
    if let Some(t) = package_tools() {
        let v: serde_json::Value = fs::read_to_string(t.join("build").join("dump_hashes.json")).ok().and_then(|x| serde_json::from_str(&x).ok()).unwrap_or_default();
        return dump::hash_builds(&v);
    }
    dump::supported_builds(repo)
}

/// The dump at `path` as Setup uses it: the player's base game files and the install's nup_dump are where a patch dump's base is
/// looked for, and the player's chosen version picks among the usable ones.
fn scan_dump(cfg: &Config, path: &str, repo: &Path) -> dump::DumpReport {
    let mut bases = Vec::new();
    if !cfg.base_dump_dir.trim().is_empty() {
        bases.push(PathBuf::from(cfg.base_dump_dir.trim()));
    }
    bases.extend(nup_dir(cfg).ok());
    dump::scan(path, &builds_of(repo), &bases, &cfg.game_build)
}

fn jobs_of(cfg: &Config) -> usize {
    if cfg.jobs > 0 {
        return cfg.jobs as usize;
    }
    let jobs = std::thread::available_parallelism().map(|n| n.get().saturating_sub(1)).unwrap_or(2).max(1);
    if NATIVE {
        native::auto_jobs(jobs, &fs::read_to_string("/proc/meminfo").unwrap_or_default())
    } else {
        jobs
    }
}

#[derive(Serialize)]
struct Overview {
    repo_dir: String,
    repo_ok: bool,
    game_dir: String,
    exe: String,
    exe_exists: bool,
    /// The run folder (where Set up builds the game and the game writes its files) cannot be written: Program Files or another
    /// protected folder.
    not_writable: bool,
    /// Free space on the run folder's drive, in bytes (None: cannot tell).
    free_bytes: Option<u64>,
    /// A finished build whose ObeliskChamber.exe is gone: most often an antivirus quarantined it (EXE_GONE).
    exe_gone: bool,
}

// A window alone isn't enough to confirm a new runtime. Wait for the UI to boot.
#[tauri::command]
fn launcher_ready(_app: AppHandle) {
    #[cfg(windows)]
    webview2::ready(|| !load_config(&_app).skip_update_check);
}

#[tauri::command]
fn get_config(app: AppHandle) -> Result<Config, String> {
    // Pages can send this whole object back to save_config. Never give them defaults on a read error.
    read_config(&config_path(&app)?)
}

// The UI and a finished pipeline build both update launcher.json through the same temporary file.
static CONFIG_WRITE: std::sync::Mutex<()> = std::sync::Mutex::new(());

#[tauri::command]
fn save_config(app: AppHandle, mut config: Config) -> Result<(), String> {
    // The pages send the whole Config as it was when they opened. The pipeline-build fields are written in the background
    // (start_pipeline_build), so the copy on disk wins for them: an older copy would make the next Play build the pipelines again.
    let path = config_path(&app)?;
    let _guard = CONFIG_WRITE.lock().unwrap();
    let disk = read_config(&path).map_err(|e| format!("cannot save launcher settings: {e}"))?;
    if disk.repo_dir != config.repo_dir || disk.game_dir != config.game_dir {
        let dir = game_dir_of(&config, &need_repo(&config)?);
        if !diskspace::writable(&dir) {
            return Err(format!("Cannot write to the run folder {}", dir.display()));
        }
        settings::read(&dir, None)?;
    }
    if path.is_file() {
        config.pipelines_driver = disk.pipelines_driver;
        config.pipelines_cold_log = disk.pipelines_cold_log;
    }
    let text = serde_json::to_string_pretty(&config).map_err(|e| e.to_string())?;
    settings::write_atomic(&path, &text).map_err(|e| format!("cannot save launcher settings: {e}"))
}

/// The layout archives the launcher's "game art" look reads (launcher/src/gameart.js).
const GAME_LAYOUTS: [&str; 4] = ["Title.arc", "CommonMenu.arc", "Common.arc", "Textures/Common.arc"];

/// One of the game's layout archives, from the player's own dump, unpacked (zstd). The bytes go to the page as they are and are
/// written nowhere. The archive is looked for in the dump's romfs/Layout: the folder itself, base/ and each of updates/.
#[tauri::command]
fn read_game_layout(app: AppHandle, name: String) -> Result<tauri::ipc::Response, String> {
    if !GAME_LAYOUTS.contains(&name.as_str()) {
        return Err(format!("not a layout the launcher reads: {name}"));
    }
    let cfg = load_config(&app);
    if cfg.dump_dir.is_empty() {
        return Err("no game files chosen yet".into());
    }
    let root = PathBuf::from(&cfg.dump_dir);
    let mut places = vec![root.join("romfs"), root.join("base").join("romfs")];
    if let Ok(entries) = fs::read_dir(root.join("updates")) {
        for e in entries.flatten() {
            places.push(e.path().join("romfs"));
        }
    }
    let rel: PathBuf = name.split('/').collect();
    for romfs in places {
        let plain = romfs.join("Layout").join(&rel);
        let mut packed = plain.clone().into_os_string();
        packed.push(".zst");
        let packed = PathBuf::from(packed);
        if packed.is_file() {
            let data = fs::read(&packed).map_err(|e| format!("cannot read {}: {}", packed.display(), e))?;
            let bytes = zstd::stream::decode_all(&data[..]).map_err(|e| format!("cannot unpack {}: {}", packed.display(), e))?;
            return Ok(tauri::ipc::Response::new(bytes));
        }
        if plain.is_file() {
            let bytes = fs::read(&plain).map_err(|e| format!("cannot read {}: {}", plain.display(), e))?;
            return Ok(tauri::ipc::Response::new(bytes));
        }
    }
    Err(format!("{name} is not in the chosen game files"))
}

/// Async, so the disk checks (a sleeping external or network drive) never hold the window.
#[tauri::command]
async fn get_overview(app: AppHandle) -> Overview {
    tauri::async_runtime::spawn_blocking(move || overview(&app)).await.unwrap_or_else(|_| overview_none(""))
}

fn overview_none(repo_dir: &str) -> Overview {
    Overview {
        repo_dir: repo_dir.to_string(),
        repo_ok: false,
        game_dir: String::new(),
        exe: String::new(),
        exe_exists: false,
        not_writable: false,
        free_bytes: None,
        exe_gone: false,
    }
}

fn overview(app: &AppHandle) -> Overview {
    let cfg = load_config(app);
    match repo_of(&cfg) {
        Some(repo) => {
            let exe = if package_tools().is_some() { game_dir_of(&cfg, &repo).join(GAME) } else { setup::exe_path(&repo) };
            let game_dir = game_dir_of(&cfg, &repo);
            Overview {
                repo_dir: dump::fwd(&repo),
                repo_ok: true,
                game_dir: dump::fwd(&game_dir),
                exe_exists: exe.is_file(),
                exe: dump::fwd(&exe),
                not_writable: !diskspace::writable(&game_dir),
                free_bytes: diskspace::free_bytes(&game_dir),
                exe_gone: package_tools().is_some() && !exe.is_file() && game_dir.join("build").join("done.json").is_file(),
            }
        }
        None => overview_none(&cfg.repo_dir),
    }
}

#[tauri::command]
async fn pick_folder(app: AppHandle, title: String, start: Option<String>) -> Option<String> {
    let mut dlg = app.dialog().file().set_title(title);
    if let Some(s) = start.filter(|s| PathBuf::from(s).is_dir()) {
        dlg = dlg.set_directory(s);
    }
    dlg.blocking_pick_folder().and_then(|p| p.into_path().ok()).map(|p| dump::fwd(&p))
}

#[tauri::command]
async fn pick_nup(app: AppHandle, start: Option<String>) -> Option<String> {
    let mut dlg = app.dialog().file().set_title("Choose your .nup package").add_filter("NUP package", &["nup"]);
    if let Some(s) = start.filter(|s| PathBuf::from(s).is_dir()) {
        dlg = dlg.set_directory(s);
    }
    dlg.blocking_pick_file().and_then(|p| p.into_path().ok()).map(|p| dump::fwd(&p))
}

#[derive(Serialize, Clone)]
struct NupProgress {
    done: u64,
    total: u64,
    file: String,
}

/// Unpacks a .nup (https://github.com/a55uka/nup) into `<repo>/game/nup_dump` (base/ and updates/<version>/, the layout of a dump
/// folder) and returns that folder. Emits "nup-progress". A finished unpack of the same package is reused.
#[tauri::command]
async fn import_nup(app: AppHandle, state: State<'_, Arc<setup::Shared>>, path: String, current: String, base: Option<String>, build: Option<String>) -> Result<nup::Imported, String> {
    if state.progress.lock().unwrap().state == "running" {
        return Err("Setup is running. Pause it first.".into());
    }
    let mut cfg = with_choice(load_config(&app), base, build);
    cfg.dump_dir = current;
    let lease = reserve_game(&cfg)?;
    if game_running(&app) { return Err("Wait until the game has finished, then try again.".into()); }
    let out = nup_dir(&cfg)?;
    let src = PathBuf::from(path.trim());
    let emitter = app.clone();
    let res = tauri::async_runtime::spawn_blocking(move || {
        let _lease = lease;
        let mut last = 0u64;
        let imported = nup::extract(
            &cfg,
            &src,
            &out,
            &mut |done, total, file| {
                if total == 0 || done == total || done - last >= total / 100 {
                    last = done;
                    let _ = emitter.emit("nup-progress", NupProgress { done, total, file: file.to_string() });
                }
            },
            &|| false,
        )?;
        // A replacement can change ExeFS without changing the saved path or build ID.
        setup::forget_build_check();
        Ok::<_, String>(imported)
    })
    .await
    .map_err(|e| e.to_string())??;
    Ok(res)
}

/// The Setup page's base game files and version choice over the saved ones: None keeps the saved value.
fn with_choice(mut cfg: Config, base: Option<String>, build: Option<String>) -> Config {
    if let Some(b) = base {
        cfg.base_dump_dir = b.trim().to_string();
    }
    if let Some(b) = build {
        cfg.game_build = b.trim().to_uppercase();
    }
    cfg
}

#[tauri::command]
fn validate_dump(app: AppHandle, path: String, base: Option<String>, build: Option<String>) -> Result<dump::DumpReport, String> {
    let cfg = with_choice(load_config(&app), base, build);
    Ok(scan_dump(&cfg, &path, &need_repo(&cfg)?))
}

#[tauri::command]
fn save_dump(app: AppHandle, path: String, base: Option<String>, build: Option<String>) -> Result<dump::DumpReport, String> {
    let mut cfg = with_choice(read_config(&config_path(&app)?)?, base, build);
    let report = scan_dump(&cfg, &path, &need_repo(&cfg)?);
    if report.chosen.is_none() {
        return Err(report.errors.join(" "));
    }
    cfg.dump_dir = report.path.clone();
    save_config(app, cfg)?;
    Ok(report)
}

#[tauri::command]
fn read_settings(app: AppHandle) -> Result<settings::SettingsDump, String> {
    let cfg = load_config(&app);
    let repo = need_repo(&cfg)?;
    let version = scan_dump(&cfg, &cfg.dump_dir, &repo).scene_version();
    let dir = game_dir_of(&cfg, &repo);
    let exe = if package_tools().is_some() { dir.join(GAME) } else { setup::exe_path(&repo) };
    let mut data = settings::read(&dir, version)?;
    data.native_hooks = settings::native_hooks(&dir, &exe, data.game_version.as_deref());
    Ok(data)
}

/// The GPU the game last ran on (settings::gpu_status), for the Experimental tab's vendor rows. None before the first run.
#[tauri::command]
fn gpu_status(app: AppHandle) -> Result<Option<settings::GpuStatus>, String> {
    let cfg = load_config(&app);
    let repo = need_repo(&cfg)?;
    let game = game_dir_of(&cfg, &repo);
    let exe = if package_tools().is_some() { game.join(GAME) } else { setup::exe_path(&repo) };   // as get_overview
    let exe_dir = exe.parent().map(Path::to_path_buf).unwrap_or_else(|| game.clone());
    Ok(settings::gpu_status(&[&game, &exe_dir]))
}

#[tauri::command]
fn write_settings(app: AppHandle, edits: Vec<settings::Edit>) -> Result<(), String> {
    let cfg = load_config(&app);
    settings::apply(&game_dir_of(&cfg, &need_repo(&cfg)?), &edits)
}

/// What one upscaler / frame generation feature finds (Settings): `found` only when every file it needs is in one folder.
#[derive(Serialize)]
struct FeatureFiles {
    found: bool,
    /// the folder the game will use (found), or the files missing and where they were looked for
    detail: String,
}

#[derive(Serialize)]
struct UpscalerFiles {
    fsr_upscaling: FeatureFiles,
    fsr_framegen: FeatureFiles,
    dlss: FeatureFiles,
    dlss_framegen: FeatureFiles,
    /// NVIDIA files in the Streamline folder the game does not use (not needed by DLSS, nor by frame generation when it is off)
    dlss_unused: Vec<String>,
    xess: FeatureFiles,
}

/// The folders the game searches (runtime/src/gfx/extras/ffx_files.cpp, temporal_dlss.cpp, temporal_xess.cpp): the setting's folder (a file in it counts), then
/// `upscalers/<sub>` next to the game, next to the launcher and in the run folder.
fn upscaler_dirs(setting: &str, sub: &str, game: &Path, exe: &Path) -> Vec<PathBuf> {
    let mut v: Vec<PathBuf> = Vec::new();
    let s = setting.trim();
    if !s.is_empty() {
        let p = PathBuf::from(s);
        v.push(if p.is_file() { p.parent().map(|d| d.to_path_buf()).unwrap_or(p) } else { p });
    }
    for base in [exe.parent().map(|d| d.to_path_buf()).unwrap_or_default(), exe_dir(), game.to_path_buf()] {
        let d = base.join("upscalers").join(sub);
        if !v.contains(&d) {
            v.push(d);
        }
    }
    v
}

fn files_in(dirs: &[PathBuf], sets: &[&[&str]], what: &str) -> FeatureFiles {
    for d in dirs {
        for set in sets {
            if set.iter().all(|f| d.join(f).is_file()) {
                return FeatureFiles { found: true, detail: dump::fwd(d) };
            }
        }
    }
    // the first folder holding any of the files says which ones it lacks
    for d in dirs {
        let set = sets[0];
        let have: Vec<&str> = set.iter().copied().filter(|f| d.join(f).is_file()).collect();
        if !have.is_empty() {
            let lack: Vec<&str> = set.iter().copied().filter(|f| !d.join(f).is_file()).collect();
            return FeatureFiles { found: false, detail: format!("{} lacks {}", dump::fwd(d), lack.join(", ")) };
        }
    }
    FeatureFiles { found: false, detail: format!("{} not found in {}", what, dirs.iter().map(|d| dump::fwd(d)).collect::<Vec<_>>().join(", ")) }
}

#[tauri::command]
fn upscaler_files(app: AppHandle, fsr_dir: String, dlss_dir: String, xess_dir: Option<String>, frame_gen_dlss: Option<bool>) -> Result<UpscalerFiles, String> {
    let cfg = load_config(&app);
    let repo = need_repo(&cfg)?;
    let game = game_dir_of(&cfg, &repo);
    let exe = if package_tools().is_some() { game.join(GAME) } else { setup::exe_path(&repo) };
    let fsr = upscaler_dirs(&fsr_dir, "fsr", &game, &exe);
    // Streamline: the game takes the setting's folder, else the first default folder holding sl.interposer.dll, and needs every file there
    let sl = upscaler_dirs(&dlss_dir, "streamline", &game, &exe);
    let sl_pick: Vec<PathBuf> = if !dlss_dir.trim().is_empty() {
        sl[..1].to_vec()
    } else {
        sl.iter().find(|d| d.join("sl.interposer.dll").is_file()).cloned().map(|d| vec![d]).unwrap_or(sl.clone())
    };
    // XeSS (runtime/src/gfx/extras/temporal_xess.cpp): libxess.dll in the setting's folder, upscalers/xess, else next to the game
    let mut xess = upscaler_dirs(xess_dir.as_deref().unwrap_or(""), "xess", &game, &exe);
    if let Some(d) = exe.parent() {
        xess.push(d.to_path_buf());
    }
    const DLSS: [&str; 4] = ["sl.interposer.dll", "sl.common.dll", "sl.dlss.dll", "nvngx_dlss.dll"];
    const DLSS_G: [&str; 9] =
        ["sl.interposer.dll", "sl.common.dll", "sl.dlss.dll", "nvngx_dlss.dll", "sl.dlss_g.dll", "sl.reflex.dll", "sl.pcl.dll", "nvngx_dlssg.dll", "NvLowLatencyVk.dll"];
    // Files of the Streamline SDK the game never asks for. Streamline skips the plugins, but NVIDIA's NGX still loads a stray nvngx_*.dll it finds
    // there (nvngx_deepdvc.dll). sl.pcl.dll stays: the game's Streamline needs it. The frame generation files count as unused while it is off.
    const DLSS_UNUSED: [&str; 7] = ["sl.deepdvc.dll", "sl.directsr.dll", "sl.dlss_d.dll", "sl.nis.dll", "sl.nvperf.dll", "nvngx_deepdvc.dll", "nvngx_dlssd.dll"];
    const DLSS_UNUSED_NO_FG: [&str; 4] = ["sl.dlss_g.dll", "sl.reflex.dll", "nvngx_dlssg.dll", "NvLowLatencyVk.dll"];
    let dlss_unused: Vec<String> = match sl_pick.iter().find(|d| d.join("sl.interposer.dll").is_file()) {
        Some(d) => {
            let fg = frame_gen_dlss.unwrap_or(false);
            DLSS_UNUSED
                .iter()
                .chain(if fg { [].iter() } else { DLSS_UNUSED_NO_FG.iter() })
                .filter(|f| d.join(f).is_file())
                .map(|f| f.to_string())
                .collect()
        }
        None => Vec::new(),
    };
    Ok(UpscalerFiles {
        fsr_upscaling: files_in(&fsr, &[&["amd_fidelityfx_upscaler_vk.dll"], &["amd_fidelityfx_vk.dll"]], "amd_fidelityfx_upscaler_vk.dll"),
        fsr_framegen: files_in(&fsr, &[&["amd_fidelityfx_vk.dll"]], "amd_fidelityfx_vk.dll (FidelityFX SDK v1.1.4)"),
        dlss: files_in(&sl_pick, &[&DLSS], "the Streamline files"),
        dlss_framegen: files_in(&sl_pick, &[&DLSS_G], "the Streamline frame generation files"),
        dlss_unused,
        xess: files_in(&xess, &[&["libxess.dll"]], "libxess.dll"),
    })
}

#[derive(Serialize)]
struct SetupStatus {
    mod_results: Vec<mods::PartResult>,
    progress: setup::Progress,
    steps: Vec<setup::StepState>,
    complete: bool,
    tools: Vec<setup::Tool>,
    log: Vec<String>,
    jobs: usize,
    /// running from the release package (no build tools needed)
    package: bool,
    /// why this PC's processor cannot run the compiled game (missing CMPXCHG16B / SSE4.2 / POPCNT), if it cannot
    cpu_problem: Option<String>,
    /// set when this processor gets the compatible build of the game code (no FMA3: cpu.rs)
    cpu_note: Option<String>,
}

#[tauri::command]
fn setup_status(app: AppHandle, state: State<Arc<setup::Shared>>) -> SetupStatus {
    let cfg = load_config(&app);
    let mut progress = state.progress.lock().unwrap().clone();
    progress.warnings = state.warnings.lock().unwrap().clone();
    if progress.state.is_empty() {
        progress.state = "idle".into();
    }
    let running = (progress.state == "running").then(|| progress.step.clone());
    let p = paths(&cfg).ok();
    let steps = p.as_ref().map(|p| setup::steps(p, running.as_deref())).unwrap_or_default();
    let current = running.is_none() && steps.iter().any(|s| s.id == "build" && s.state == "done");
    SetupStatus {
        mod_results: p.as_ref().filter(|_| current).map(setup::mod_results).unwrap_or_default(),
        complete: !steps.is_empty() && steps.iter().all(|s| s.state == "done"),
        steps,
        progress,
        tools: setup::check_tools(package_tools().is_some()),
        package: package_tools().is_some(),
        cpu_problem: cpu::check(),
        cpu_note: cpu::note(),
        log: state.log.lock().unwrap().iter().cloned().collect(),
        jobs: jobs_of(&cfg),
    }
}

#[tauri::command]
fn start_setup(app: AppHandle, state: State<Arc<setup::Shared>>) -> Result<(), String> {
    if let Some(why) = cpu::check() {
        return Err(why);
    }
    if game_running(&app) {
        return Err("The game is running: close it first, then Set up (it rebuilds files the game has open).".into());
    }
    if updating(&app) {
        return Err("An update is being installed: wait for it, then Set up.".into());
    }
    unfinished_update(&app)?;
    let cfg = load_config(&app);
    let lease = reserve_game(&cfg)?;
    let p = paths(&cfg)?;
    // each update's own saves and mods (layout.rs): the folders of the layout before change once, before Set up reads the mods
    native::preflight(&p)?;
    let moved = saves::flip_folders_or_stop(&p.game_dir)?;
    {
        let mut pr = state.progress.lock().unwrap();
        if pr.state == "running" {
            return Err("Setup is already running.".into());
        }
        *pr = setup::Progress { state: "running".into(), step: "python".into(), message: "Starting...".into(), ..Default::default() };
    }
    let shared = state.inner().clone();
    shared.cancel.store(false, Ordering::SeqCst);
    let jobs = jobs_of(&cfg);
    std::thread::spawn(move || {
        let a1 = app.clone();
        let a2 = app.clone();
        let emit = move |p: setup::Progress| {
            let _ = a1.emit("setup-status", p);
        };
        let emit_log = move |lines: Vec<String>| {
            let _ = a2.emit("setup-log", lines);
        };
        if !moved.is_empty() {
            emit_log(moved);
        }
        let end = setup::run(&shared, &p, jobs, &emit, &emit_log);
        drop(lease);
        let _ = app.emit("setup-status", end);
    });
    Ok(())
}

#[tauri::command]
fn cancel_setup(state: State<Arc<setup::Shared>>) {
    state.cancel.store(true, Ordering::SeqCst);
    setup::kill_tree(state.pid.load(Ordering::SeqCst));
}

#[tauri::command]
async fn play(app: AppHandle) -> Result<(), String> {
    tauri::async_runtime::spawn_blocking(move || play_checked(app)).await.map_err(|e| e.to_string())?
}

fn play_checked(app: AppHandle) -> Result<(), String> {
    let state = app.state::<Arc<setup::Shared>>();
    if state.progress.lock().unwrap().state == "running" {
        return Err("Setup is running. Wait for it or pause it first.".into());
    }
    if trinity::updating() {
        return Err("Trinity Core is being updated: wait a moment, then press Play.".into());
    }
    if saves::replacing() {
        return Err("The saves are being restored or imported: wait for that, then play.".into());
    }
    if updating(&app) {
        return Err("An update is being installed: wait for it, then play.".into());
    }
    unfinished_update(&app)?;
    let cfg = load_config(&app);
    let lease = reserve_play(&game_dir_of(&cfg, &need_repo(&cfg)?), game_running(&app))?;
    let p = paths(&cfg)?;
    native::preflight(&p)?;
    if !setup::ready_to_start(&p)? {
        // a finished build whose exe is gone: most often an antivirus quarantined it (it is built on this PC and not signed)
        if p.package.is_some() && p.in_game(&["build", "done.json"]).is_file() && !p.exe().is_file() {
            return Err(EXE_GONE.into());
        }
        return Err("Setup is not finished: open Setup and press Set up.".into());
    }
    for line in saves::flip_folders_or_stop(&p.game_dir)? {
        eprintln!("{line}");
    }
    settings::ensure_play_paths(&p.game_dir, &p)?;
    saves::recover(&p.game_dir)?;
    // the bundled Trinity Core (trinity.rs): installed or brought up to the bundled version before the game reads its mods
    if !NATIVE {
        if let Err(e) = trinity::ensure_installed(&exe_dir(), &p.mods()) {
            eprintln!("[trinity] {e}");
        }
    }
    play::set_auto_backup(!cfg.no_save_backups);
    if cfg.build_pipelines {
        let driver = pipelines::driver_fingerprint();
        let why = pipelines::reasons(&p.game_dir, &p.exe(), &cfg.pipelines_driver, driver.as_deref(), cfg.pipelines_cold_log);
        if !why.is_empty() {
            return start_pipeline_build(&app, &p, &cfg, driver, false, Some(cfg.minimize_on_play), lease);
        }
    }
    play::start(&app, &p.exe(), &p.game_dir, &exe_dir(), cfg.minimize_on_play, &cfg.runner, lease)
}

/// The Setup page's "Rebuild the game code": the next Set up builds ObeliskChamber.exe again (setup::forget_build).
#[tauri::command]
fn rebuild_game_code(app: AppHandle, state: State<Arc<setup::Shared>>) -> Result<(), String> {
    if state.progress.lock().unwrap().state == "running" {
        return Err("Setup is already running.".into());
    }
    if game_running(&app) {
        return Err("The game is running: close it first, then rebuild.".into());
    }
    if updating(&app) {
        return Err("An update is being installed: wait for it first.".into());
    }
    let cfg = load_config(&app);
    let _lease = reserve_game(&cfg)?;
    let p = paths(&cfg)?;
    native::check_install(&p.game_dir, p.package.as_deref())?;
    setup::forget_build(&p)
}

fn remember_pipeline(path: &Path, driver: Option<String>, log_seen: u64, read: impl FnOnce(&Path) -> Result<Config, String>) {
    let _guard = CONFIG_WRITE.lock().unwrap();
    let Ok(mut c) = read(path) else { return };
    if c.pipelines_cold_log == log_seen && driver.as_ref().map_or(true, |d| d == &c.pipelines_driver) {
        return;
    }
    c.pipelines_cold_log = log_seen;
    if let Some(d) = driver {
        c.pipelines_driver = d;
    }
    if let Ok(text) = serde_json::to_string_pretty(&c) {
        let _ = settings::write_atomic(path, &text);
    }
}

/// Runs ObeliskChamber.exe --build-pipelines (pipelines.rs); a finished build remembers the drivers it ran with.
fn start_pipeline_build(app: &AppHandle, p: &setup::Paths, cfg: &Config, driver: Option<String>, force: bool, play_after: Option<bool>, lease: Lease) -> Result<(), String> {
    let app2 = app.clone();
    let log_seen = pipelines::log_stamp(&p.game_dir);
    let remember = Box::new(move |st: &pipelines::BuildStatus| {
        if let Ok(path) = config_path(&app2) {
            // A stopped build must resume on the next Play, so keep the previous driver.
            remember_pipeline(&path, driver.filter(|_| st.state != "stopped"), log_seen, read_config);
        }
    });
    pipelines::start(app, &p.exe(), &p.game_dir, &exe_dir(), &cfg.runner, force, play_after, remember, lease)
}

/// The Play page's "Build pipelines" button: builds what is not built yet for this GPU and driver (force: every recorded key).
#[tauri::command]
async fn build_pipelines(app: AppHandle, force: Option<bool>) -> Result<(), String> {
    tauri::async_runtime::spawn_blocking(move || build_pipelines_checked(app, force)).await.map_err(|e| e.to_string())?
}

fn build_pipelines_checked(app: AppHandle, force: Option<bool>) -> Result<(), String> {
    let state = app.state::<Arc<setup::Shared>>();
    if state.progress.lock().unwrap().state == "running" {
        return Err("Setup is running. Wait for it or pause it first.".into());
    }
    if updating(&app) {
        return Err("An update is being installed: wait for it first.".into());
    }
    unfinished_update(&app)?;
    let cfg = load_config(&app);
    let lease = reserve_play(&game_dir_of(&cfg, &need_repo(&cfg)?), game_running(&app))?;
    let p = paths(&cfg)?;
    native::preflight(&p)?;
    if !setup::ready_to_start(&p)? {
        return Err("Setup is not finished: open Setup and press Set up.".into());
    }
    settings::ensure_play_paths(&p.game_dir, &p)?;
    start_pipeline_build(&app, &p, &cfg, pipelines::driver_fingerprint(), force.unwrap_or(false), None, lease)
}

/// Skip: the build saves what it has and ends (a Play that started it then starts the game).
#[tauri::command]
fn skip_pipelines() {
    pipelines::skip();
}

/// Linux: whether Steam is installed and the shortcut to ObeliskChamber.exe exists.
#[tauri::command]
async fn steam_status(app: AppHandle) -> steam::State {
    // off the main thread: it reads the dump folder and walks /proc
    let none = steam::State { available: false, running: false, added: false };
    if !cfg!(target_os = "linux") {
        return none;
    }
    tauri::async_runtime::spawn_blocking(move || match paths(&load_config(&app)) {
        Ok(p) => steam::state(&native::steam_target(&p)),
        Err(_) => steam::State { available: false, running: false, added: false },
    })
    .await
    .unwrap_or(none)
}

/// Linux: adds ObeliskChamber.exe to Steam as a non-Steam game. Steam has to be closed for that: when it runs, the player is asked first.
#[tauri::command]
async fn add_to_steam(app: AppHandle) -> Result<String, String> {
    use tauri_plugin_dialog::{MessageDialogButtons, MessageDialogKind};
    let cfg = load_config(&app);
    let p = paths(&cfg)?;
    let exe = native::steam_target(&p);
    if NATIVE {
        native::preflight(&p)?;
        if !setup::complete(&p) || !exe.is_file() {
            return Err("Run Set up from the Linux AppImage before adding the game to Steam.".into());
        }
    }
    if !exe.is_file() {
        return Err("ObeliskChamber.exe is not built yet. Run Set up first.".into());
    }
    let close = if steam::state(&exe).running {
        app.dialog()
            .message("Steam saves its game list when it closes, so it has to close while the launcher adds the game. It is started again right after.")
            .title("Add to Steam")
            .kind(MessageDialogKind::Info)
            .buttons(MessageDialogButtons::OkCancelCustom("Close Steam and add".into(), "Cancel".into()))
            .blocking_show()
    } else {
        false
    };
    if steam::state(&exe).running && !close {
        return Err("Not added: Steam is still running.".into());
    }
    // the upscaler DLLs next to the launcher: ObeliskChamber.exe finds them by itself when the run folder is the install folder
    let launcher_dir = (p.game_dir != exe_dir()).then(|| dump::game_path(&exe_dir()));
    let game_dir = p.game_dir.clone();
    // what ObeliskChamber.ini points the game at, for Flatpak Steam's sandbox
    let reads = steam_reads(&p);
    tauri::async_runtime::spawn_blocking(move || steam::add(&exe, &game_dir, launcher_dir.as_deref(), &reads, close)).await.map_err(|e| e.to_string())?
}

fn steam_reads(p: &setup::Paths) -> Vec<PathBuf> {
    let mut reads = vec![p.game_dir.clone(), p.romfs.clone(), p.plain_exefs(), exe_dir()];
    reads.extend(p.dlc.clone());
    reads.extend(p.romfs_patch.clone());
    reads
}

#[tauri::command]
fn run_mods(state: State<play::PlayState>) -> Option<mods::LastRun> {
    let status = state.0.lock().unwrap().clone();
    let dir = status.mods_dir.as_ref()?.parent()?;
    mods::last_run(dir).filter(|r| !status.run.is_empty() && r.run == status.run)
}

#[tauri::command]
fn open_run_mods(state: State<play::PlayState>) -> Result<(), String> {
    let dir = state.0.lock().unwrap().mods_dir.clone().ok_or("No mods for this run.")?;
    play::open_with_shell(&dir)
}

#[tauri::command]
fn game_status(state: State<play::PlayState>) -> play::Status {
    state.0.lock().unwrap().clone()
}

#[tauri::command]
fn open_game_file(app: AppHandle, name: String) -> Result<(), String> {
    if !play::REPORT_FILES.contains(&name.as_str()) {
        return Err("That file cannot be opened from here.".into());
    }
    let cfg = load_config(&app);
    let path = game_dir_of(&cfg, &need_repo(&cfg)?).join(&name);
    if !path.is_file() {
        return Err(format!("{name} does not exist."));
    }
    play::open_with_shell(&path)
}

#[tauri::command]
fn open_game_dir(app: AppHandle) -> Result<(), String> {
    let cfg = load_config(&app);
    let dir = game_dir_of(&cfg, &need_repo(&cfg)?);
    fs::create_dir_all(&dir).map_err(|e| e.to_string())?;
    play::open_with_shell(&dir)
}

/// Opens <run folder>/mods ([fs] mods), creating it: RomFS mods go in mods/<name>/romfs.
#[tauri::command]
fn open_mods_dir(app: AppHandle, target: Option<String>) -> Result<(), String> {
    let current = mods_target(&app)?;
    let dir = match target { Some(key) => current.checked(&key)?, None => current.root };
    fs::create_dir_all(&dir).map_err(|e| e.to_string())?;
    play::open_with_shell(&dir)
}

// ---- bug report (diag.rs) ----

/// Makes the bug-report zip in <run folder>/bug-reports/ and shows it in the file manager. Nothing is sent anywhere.
#[tauri::command]
async fn make_bug_report(app: AppHandle) -> Result<diag::Report, String> {
    let cfg = load_config(&app);
    let repo = need_repo(&cfg)?;
    let game_dir = game_dir_of(&cfg, &repo);
    let setup_log = if package_tools().is_some() { game_dir.join("setup.log") } else { repo.join("work").join("setup.log") };
    let launcher_json = config_path(&app).ok();
    // where the report goes when the run folder cannot be written: the launcher's own settings folder, else the temp folder
    let fallback = launcher_json.as_ref().and_then(|j| j.parent().map(Path::to_path_buf)).unwrap_or_else(std::env::temp_dir);
    let paths = paths(&cfg).ok();
    let report = tauri::async_runtime::spawn_blocking(move || {
        let mut parts: Vec<diag::Part> = Vec::new();
        let mut add = |name: &str, path: PathBuf| parts.push(diag::Part { name: name.into(), path });
        for f in play::REPORT_FILES {
            add(f, game_dir.join(f));
        }
        add("ObeliskChamber.ini", settings::game_ini(&game_dir));
        add("controls.ini", game_dir.join(settings::CONTROLS_INI));
        add("ObeliskChamber_mods.json", game_dir.join("ObeliskChamber_mods.json"));
        add(settings::GPU_FILE, game_dir.join(settings::GPU_FILE));
        add("setup.log", setup_log);
        if let Some(j) = launcher_json {
            add("launcher.json", j);
        }
        diag::make(&game_dir, &parts, &report_info(&game_dir, paths.as_ref()), &fallback)
    })
    .await
    .map_err(|e| e.to_string())??;
    if let Some(dir) = Path::new(&report.path).parent() {
        let _ = play::open_with_shell(dir);
    }
    Ok(report)
}

/// info.txt of a bug report: versions, system, CPU, GPU, Set up's steps and the mods.
fn report_info(game_dir: &Path, p: Option<&setup::Paths>) -> String {
    use std::fmt::Write;
    let mut s = String::new();
    let _ = writeln!(s, "ObeliskChamber bug report");
    let _ = writeln!(s, "launcher {} ({}){}", env!("CARGO_PKG_VERSION"), update::BUILD_ID.unwrap_or("no build id"), if package_tools().is_some() { ", release package" } else { ", checkout" });
    let _ = writeln!(s, "system {} {}{}", std::env::consts::OS, std::env::consts::ARCH, if under_recomplauncher() { ", under RecompLauncher" } else { "" });
    #[cfg(windows)]
    {
        use std::os::windows::process::CommandExt;
        if let Ok(o) = std::process::Command::new("cmd.exe").args(["/c", "ver"]).creation_flags(0x0800_0000).output() {
            let _ = writeln!(s, "windows {}", String::from_utf8_lossy(&o.stdout).trim());
        }
    }
    #[cfg(not(windows))]
    if let Ok(t) = fs::read_to_string("/etc/os-release") {
        if let Some(n) = t.lines().find_map(|l| l.strip_prefix("PRETTY_NAME=")) {
            let _ = writeln!(s, "linux {}", n.trim_matches('"'));
        }
    }
    let c = cpu::probe();
    let _ = writeln!(s, "cpu {} (fma {}, avx {}, sse4.2 {}, popcnt {}, cx16 {}), build variant {}", c.brand.trim(), c.fma, c.avx, c.sse42, c.popcnt, c.cx16, cpu::variant_for(&c).unwrap_or("none"));
    match settings::gpu_status(&[game_dir]) {
        Some(g) => {
            let _ = writeln!(s, "gpu {} ({}), from the last run", g.name, g.vendor);
        }
        None => {
            let _ = writeln!(s, "gpu unknown (no {} yet)", settings::GPU_FILE);
        }
    }
    if let Some(p) = p {
        let _ = writeln!(s, "\nset up steps:");
        for st in setup::steps(p, None) {
            let _ = writeln!(s, "  {} {}{}", st.state, st.id, if st.detail.is_empty() { String::new() } else { format!(": {}", st.detail) });
        }
    }
    let m = mods::snapshot(game_dir, &mods::mods_root(game_dir), None);
    let _ = writeln!(s, "\nmods ({}, priority {}):", m.mods.len(), m.priority);
    for e in &m.mods {
        let on = if e.off_by_name { "off" } else { "on " };
        let _ = writeln!(
            s,
            "  {on} {} {}{} romfs {} exefs {} patches {} dlls {} sites {}{}",
            e.folder,
            e.version.as_deref().unwrap_or("-"),
            if e.name != e.folder { format!(" \"{}\"", e.name) } else { String::new() },
            e.romfs_on,
            e.exefs_on,
            e.patches,
            e.dlls,
            e.sites,
            e.gamebanana_id.as_deref().map(|g| format!(" gamebanana {g}")).unwrap_or_default()
        );
    }
    if !m.clashes.is_empty() {
        let _ = writeln!(s, "clashes: {}", m.clashes.len());
    }
    s
}

// ---- saves (saves.rs) ----

/// The game's run folder (where save-backups/ goes).
fn saves_game_dir(app: &AppHandle) -> Result<PathBuf, String> {
    let cfg = load_config(app);
    flipped(game_dir_of(&cfg, &need_repo(&cfg)?))
}

fn saves_may_change(app: &AppHandle) -> Result<(), String> {
    if game_running(app) {
        return Err("The game is running: close it first, then change the saves.".into());
    }
    Ok(())
}

const LAUNCHER_VERSION: &str = env!("CARGO_PKG_VERSION");

#[tauri::command]
async fn saves_info(app: AppHandle) -> Result<saves::Info, String> {
    let dir = saves_game_dir(&app)?;
    tauri::async_runtime::spawn_blocking(move || {
        if let Ok(_lease) = reserve(&dir) { saves::recover(&dir)?; }
        Ok(saves::info(&dir))
    }).await.map_err(|e| e.to_string())?
}

#[tauri::command]
async fn saves_backup_now(app: AppHandle) -> Result<saves::Backup, String> {
    let lease = reserve_change(&app, || saves_may_change(&app))?;
    let dir = saves_game_dir(&app)?;
    tauri::async_runtime::spawn_blocking(move || { let _lease = lease; saves::backup(&dir, "manual", LAUNCHER_VERSION) }).await.map_err(|e| e.to_string())?
}

/// Puts a backup back; returns the safety copy of the saves it replaced (None when there were none).
#[tauri::command]
async fn saves_restore(app: AppHandle, name: String, target: saves::Destination) -> Result<Option<saves::Backup>, String> {
    let lease = reserve_change(&app, || saves_may_change(&app))?;
    let dir = saves_game_dir(&app)?;
    tauri::async_runtime::spawn_blocking(move || { let _lease = lease; saves::restore(&dir, &name, LAUNCHER_VERSION, &target) }).await.map_err(|e| e.to_string())?
}

/// Chooses the save folder (or the game folder) of another install for Import.
#[tauri::command]
async fn saves_pick_import(app: AppHandle) -> Option<String> {
    app.dialog().file().set_title("Choose the other install's save folder").blocking_pick_folder().and_then(|p| p.into_path().ok()).map(|p| p.to_string_lossy().into_owned())
}

#[tauri::command]
async fn saves_import(app: AppHandle, path: String, target: saves::Destination) -> Result<Option<saves::Backup>, String> {
    let lease = reserve_change(&app, || saves_may_change(&app))?;
    let dir = saves_game_dir(&app)?;
    tauri::async_runtime::spawn_blocking(move || { let _lease = lease; saves::import(&dir, Path::new(&path), LAUNCHER_VERSION, &target) }).await.map_err(|e| e.to_string())?
}

#[tauri::command]
fn saves_open_backups(app: AppHandle) -> Result<(), String> {
    let dir = saves::backups_dir(&saves_game_dir(&app)?);
    fs::create_dir_all(&dir).map_err(|e| e.to_string())?;
    play::open_with_shell(&dir)
}

// ---- Trinity Core (trinity.rs) ----

#[derive(Serialize)]
struct TrinityStatus {
    destination: String,
    installed: Option<trinity::Installed>,
    /// the version the release package carries, if any
    bundled: Option<String>,
    /// what ensure_installed did just now, if anything
    message: Option<String>,
    /// false until Set up has finished: nothing is installed before that
    ready: bool,
    /// the mods folder's own name (mods, mods-131072: one per game update), for the page's "in <folder>/..." line
    mods_dir: String,
    /// the folders when more than one switched-on copy is in mods/ (the game would load each)
    duplicates: Vec<String>,
}

/// The Trinity page's status. Installs the bundled copy first when that is due and nothing holds the mods.
#[tauri::command]
async fn trinity_status(app: AppHandle, state: State<'_, Arc<setup::Shared>>) -> Result<TrinityStatus, String> {
    let bundled = trinity::bundled(&exe_dir()).map(|b| b.version);
    let cfg = load_config(&app);
    // before Set up has finished, the run folder may not be the one the game will use: nothing is installed yet
    let Some(p) = paths(&cfg).ok().filter(setup::complete) else {
        return Ok(TrinityStatus { destination: String::new(), installed: None, bundled, message: None, ready: false, mods_dir: "mods".into(), duplicates: Vec::new() });
    };
    let mods = p.mods();
    let mods_dir = mods.file_name().map(|n| n.to_string_lossy().into_owned()).unwrap_or_else(|| "mods".into());
    // mods/ is the newest update's folder only once the layout before has been changed (flipped): until then nothing is installed
    let lease = reserve(&p.game_dir).ok();
    let may = !NATIVE && lease.is_some() && mods_may_change(&app, &state).is_ok() && flipped(p.game_dir.clone()).is_ok();
    tauri::async_runtime::spawn_blocking(move || {
        let _lease = lease;
        let message = if may { trinity::ensure_installed(&exe_dir(), &mods)? } else { None };
        let all = trinity::find_all(&mods);
        let duplicates = if all.iter().filter(|i| i.enabled).count() > 1 { all.iter().filter(|i| i.enabled).map(|i| i.folder.clone()).collect() } else { Vec::new() };
        Ok(TrinityStatus { destination: mods.to_string_lossy().into_owned(), installed: all.into_iter().next(), bundled, message, ready: true, mods_dir, duplicates })
    })
    .await
    .map_err(|e| e.to_string())?
}

/// The latest Trinity release on GitHub.
#[tauri::command]
async fn trinity_check() -> Result<trinity::Release, String> {
    if NATIVE { return Err(native::TRINITY.into()); }
    tauri::async_runtime::spawn_blocking(trinity::latest).await.map_err(|e| e.to_string())?
}

/// Downloads, checks and installs the latest Trinity release into mods/ (the game must not be running).
#[tauri::command]
async fn trinity_update(app: AppHandle, state: State<'_, Arc<setup::Shared>>, repair: Option<(String, String)>, destination: String) -> Result<String, String> {
    if NATIVE { return Err(native::TRINITY.into()); }
    let lease = reserve_change(&app, || mods_may_change(&app, &state))?;
    let p = paths(&load_config(&app))?;
    if !setup::complete(&p) {
        return Err("Set up is not finished: open Setup and press Set up first.".into());
    }
    let dir = flipped(p.game_dir.clone())?;
    let mods = p.mods();
    tauri::async_runtime::spawn_blocking(move || {
        let _lease = lease;
        if mods.to_string_lossy() != destination { return Err("The mods folder changed. Check Trinity again.".into()); }
        if let Some((folder, version)) = repair {
            return trinity::repair(&exe_dir(), &mods, &folder, &version, &dir.join("trinity-update"));
        }
        let rel = trinity::latest()?;
        // scratch space beside mods/, so the final step is a rename on one drive
        trinity::install_release(&rel, &mods, &dir.join("trinity-update"))
    })
    .await
    .map_err(|e| e.to_string())?
}

// ---- the Mods page (mods.rs) ----

// The saved usable selection is also Set up's destination. With no available
// dump, keep managing the prepared game. Bind approvals to both versions.
struct ModsTarget {
    game: PathBuf,
    root: PathBuf,
    build: String,
    prepared: String,
}

impl ModsTarget {
    fn key(&self) -> String {
        format!("{}|{}|{}", self.root.display(), self.build, self.prepared)
    }

    fn install_root(self, shown: &str) -> Result<PathBuf, String> {
        if self.build.is_empty() { return Err("Choose your game files first.".into()); }
        self.checked(shown)
    }

    fn checked(self, shown: &str) -> Result<PathBuf, String> {
        if self.key() != shown {
            return Err("The game version or mods folder changed. Refresh Mods and check the folder again.".into());
        }
        Ok(self.root)
    }
}

fn mods_target(app: &AppHandle) -> Result<ModsTarget, String> {
    let cfg = load_config(app);
    let game = flipped(game_dir_of(&cfg, &need_repo(&cfg)?))?;
    let prepared = saves::prepared_id(&game);
    let build = paths(&cfg).map(|p| p.build).unwrap_or_else(|_| prepared.clone());
    let root = layout::with_suffix(&game.join("mods"), layout::suffix_of(&build));
    Ok(ModsTarget { game, root, build, prepared })
}

fn version_name(id: &str) -> String {
    if id.is_empty() { return String::new(); }
    if layout::suffix_of(id).is_empty() { "1.2.0".into() } else { "131072".into() }
}

/// `game_dir` after the folders of the layout before changed (saves::flip_folders_or_stop; not while the game runs: it has them
/// open). Err while they have not: the Saves and Mods pages would otherwise show and change the other update's folder.
fn flipped(game_dir: PathBuf) -> Result<PathBuf, String> {
    if NATIVE {
        native::check_install(&game_dir, package_tools().as_deref())?;
    }
    for line in saves::flip_folders_or_stop(&game_dir)? {
        eprintln!("{line}");
    }
    Ok(game_dir)
}

/// Changes to the mods wait while the game (it holds their files and reads mod.ini at its start) or Set up (it reads the patches) runs.
fn mods_may_change(app: &AppHandle, state: &setup::Shared) -> Result<(), String> {
    if game_running(app) {
        return Err("The game is running: close it first, then change the mods.".into());
    }
    if state.progress.lock().unwrap().state == "running" {
        return Err("Set up is running: wait for it, then change the mods.".into());
    }
    if updating(app) {
        return Err("An update is being installed: wait for it, then change the mods.".into());
    }
    Ok(())
}

/// The game runs: started by this launcher (or its pipeline build), or by Steam, by hand or by another launcher window.
fn game_running(app: &AppHandle) -> bool {
    play::busy(app) || saves::game_running_anywhere()
}

/// An update of the package is downloading or installing (update.rs): the package's files may be half replaced.
fn updating(app: &AppHandle) -> bool {
    app.state::<Arc<update::Shared>>().status.lock().unwrap().state == "running"
}

/// Err: an update that never ended could not be undone when the launcher started (update::cleanup), so the package is a mix of two
/// versions.
fn unfinished_update(app: &AppHandle) -> Result<(), String> {
    match app.state::<Arc<update::Shared>>().unfinished.lock().unwrap().clone() {
        Some(e) => Err(e),
        None => Ok(()),
    }
}

#[tauri::command]
async fn mods_list(app: AppHandle) -> Result<mods::Snapshot, String> {
    let lease = reserve_game(&load_config(&app)).ok();
    let dest = mods_target(&app)?;
    tauri::async_runtime::spawn_blocking(move || {
        let mut page = mods::snapshot(&dest.game, &dest.root, lease);
        page.target = dest.key();
        page.version = version_name(&dest.build);
        if !dest.prepared.is_empty() { page.prepared = version_name(&dest.prepared); }
        page
    }).await.map_err(|e| e.to_string())
}

#[tauri::command]
async fn mods_switch_all(app: AppHandle, state: State<'_, Arc<setup::Shared>>, target: String, restore: bool) -> Result<(), String> {
    let lease = reserve_change(&app, || mods_may_change(&app, &state))?;
    let root = mods_target(&app)?.checked(&target)?;
    tauri::async_runtime::spawn_blocking(move || {
        let _lease = lease;
        let result = mods::switch_all(&root, restore);
        setup::forget_build_check();
        result
    }).await.map_err(|e| e.to_string())?
}

// The changes run off the main thread: a rename or a delete of a large mod must not freeze the window.
#[tauri::command]
async fn mods_set_parts(app: AppHandle, target: String, state: State<'_, Arc<setup::Shared>>, folder: String, romfs: bool, exefs: bool) -> Result<String, String> {
    let lease = reserve_change(&app, || mods_may_change(&app, &state))?;
    let dir = mods_target(&app)?.checked(&target)?;
    tauri::async_runtime::spawn_blocking(move || { let _lease = lease; mods::set_parts(&dir, &folder, romfs, exefs) }).await.map_err(|e| e.to_string())?
}

#[tauri::command]
async fn mods_reorder(app: AppHandle, target: String, state: State<'_, Arc<setup::Shared>>, order: Vec<String>) -> Result<std::collections::BTreeMap<String, String>, String> {
    let lease = reserve_change(&app, || mods_may_change(&app, &state))?;
    let dir = mods_target(&app)?.checked(&target)?;
    tauri::async_runtime::spawn_blocking(move || { let _lease = lease; mods::reorder(&dir, &order) }).await.map_err(|e| e.to_string())?
}

#[tauri::command]
async fn mods_delete(app: AppHandle, target: String, state: State<'_, Arc<setup::Shared>>, folder: String) -> Result<(), String> {
    let lease = reserve_change(&app, || mods_may_change(&app, &state))?;
    let dir = mods_target(&app)?.checked(&target)?;
    tauri::async_runtime::spawn_blocking(move || { let _lease = lease; mods::delete(&dir, &folder) }).await.map_err(|e| e.to_string())?
}

/// Chooses a mod archive (.zip, .7z) for the installer.
#[tauri::command]
async fn mods_pick_archive(app: AppHandle) -> Option<String> {
    app.dialog().file().set_title("Choose a mod archive").add_filter("Mod archive", &["zip", "7z"]).blocking_pick_file().and_then(|p| p.into_path().ok()).map(|p| p.to_string_lossy().into_owned())
}

/// Chooses a mod folder for the installer.
#[tauri::command]
async fn mods_pick_folder(app: AppHandle) -> Option<String> {
    app.dialog().file().set_title("Choose a mod folder").blocking_pick_folder().and_then(|p| p.into_path().ok()).map(|p| p.to_string_lossy().into_owned())
}

/// Looks into an archive or a folder for mods (mod_install.rs): unpacks an archive into a staging folder inside mods/.
#[tauri::command]
async fn mods_inspect(app: AppHandle, target: String, state: State<'_, Arc<setup::Shared>>, path: String) -> Result<mod_install::Preview, String> {
    let lease = reserve_change(&app, || mods_may_change(&app, &state))?;
    let mods_dir = mods_target(&app)?.install_root(&target)?;
    tauri::async_runtime::spawn_blocking(move || { let _lease = lease; mod_install::inspect(&mods_dir, Path::new(&path)) }).await.map_err(|e| e.to_string())?
}

/// The installed folder each pick would replace, for the page to ask first.
#[tauri::command]
async fn mods_install_replaces(app: AppHandle, target: String, session: String, picks: Vec<mod_install::Pick>) -> Result<Vec<Option<String>>, String> {
    let mods_dir = mods_target(&app)?.install_root(&target)?;
    tauri::async_runtime::spawn_blocking(move || mod_install::install_replaces(&mods_dir, &session, &picks)).await.map_err(|e| e.to_string())?
}

/// Installs the picked mods of an inspected source; `win`: the new mods are moved to the top of the order (they win clashes).
#[tauri::command]
async fn mods_install(app: AppHandle, target: String, state: State<'_, Arc<setup::Shared>>, session: String, picks: Vec<mod_install::Pick>, win: bool, approved: Vec<Option<String>>) -> Result<mod_install::Installed, String> {
    let lease = reserve_change(&app, || mods_may_change(&app, &state))?;
    let dest = mods_target(&app)?;
    let game_dir = dest.game.clone();
    let root = dest.install_root(&target)?;
    tauri::async_runtime::spawn_blocking(move || {
        let _lease = lease;
        let mut done = mod_install::install_approved(&root, &session, &picks, &approved)?;
        setup::forget_build_check();
        if win && done.names.iter().any(|n| !n.contains('/')) {
            let tops: Vec<String> = mods::snapshot(&game_dir, &root, Some(None)).mods.into_iter().filter(|m| m.top_level).map(|m| m.folder).collect();
            let mut order: Vec<String> = done.names.iter().filter(|n| tops.contains(n)).cloned().collect();
            if order.is_empty() { return Ok(done); }
            order.extend(tops.into_iter().filter(|f| !done.names.contains(f)));
            // installed either way: a reorder that cannot be done is said, not an error of the install
            if let Err(e) = mods::reorder(&root, &order) {
                done.note = Some(done.note.map_or(e.clone(), |n| format!("{n} {e}")));
            }
        }
        Ok(done)
    })
    .await
    .map_err(|e| e.to_string())?
}

fn browse_on(app: &AppHandle) -> Result<Config, String> {
    let cfg = load_config(app);
    if !cfg.mods_browse {
        return Err("Browsing mods is off: turn it on in Settings, Launcher.".into());
    }
    Ok(cfg)
}

/// A page of mods from GameBanana (and the curated list, if set). Sends only the page, the sort and the search text.
#[tauri::command]
async fn mods_browse(app: AppHandle, source: String, sort: String, query: String, page: u32) -> Result<mod_browse::BrowsePage, String> {
    let cfg = browse_on(&app)?;
    tauri::async_runtime::spawn_blocking(move || mod_browse::browse_mods(&cfg.mods_registry, &source, &sort, &query, page)).await.map_err(|e| e.to_string())
}

#[tauri::command]
async fn mods_browse_detail(app: AppHandle, source: String, id: String) -> Result<mod_browse::BrowseModDetail, String> {
    let cfg = browse_on(&app)?;
    tauri::async_runtime::spawn_blocking(move || mod_browse::fetch_mod_detail(&cfg.mods_registry, &source, &id)).await.map_err(|e| e.to_string())?
}

// reserve_change serializes downloads. Only the worker holding the lease clears this flag.
static CANCEL_MOD_DOWNLOAD: std::sync::atomic::AtomicBool = std::sync::atomic::AtomicBool::new(false);

#[tauri::command]
fn mods_cancel_download() {
    CANCEL_MOD_DOWNLOAD.store(true, std::sync::atomic::Ordering::Relaxed);
}

/// Downloads one file of a mod and looks into it as the installer does ("mods-download" events give the progress); the Mods page then
/// shows the same install panel as for an archive the player picked.
#[tauri::command]
async fn mods_download(app: AppHandle, target: String, state: State<'_, Arc<setup::Shared>>, item: mod_browse::BrowseModItem, file: mod_browse::BrowseFile) -> Result<mod_install::Preview, String> {
    browse_on(&app)?;
    let lease = reserve_change(&app, || mods_may_change(&app, &state))?;
    let mods_dir = mods_target(&app)?.install_root(&target)?;
    let app2 = app.clone();
    CANCEL_MOD_DOWNLOAD.store(false, std::sync::atomic::Ordering::Relaxed);
    tauri::async_runtime::spawn_blocking(move || {
        let _lease = lease;
        mod_browse::download_and_inspect(&mods_dir, &item, &file, &CANCEL_MOD_DOWNLOAD, |p| {
            let _ = app2.emit("mods-download", p);
        })
    })
    .await
    .map_err(|e| e.to_string())?
}

/// Opens a mod's page in the browser (https only).
#[tauri::command]
fn mods_open_page(url: String) -> Result<(), String> {
    if !page_url_ok(&url) {
        return Err("Only https pages can be opened.".into());
    }
    play::open_with_shell(Path::new(&url))
}

/// The page address goes to explorer.exe (xdg-open on Linux) as one argument: https, and only the characters a plain web address
/// needs. No spaces, quotes, commas (explorer.exe splits its arguments on them) or anything a shell would read.
fn page_url_ok(url: &str) -> bool {
    url.len() <= 2048
        && url.starts_with("https://")
        && url.len() > "https://".len()
        && url.bytes().all(|b| b.is_ascii_alphanumeric() || b"-._~:/?#[]@!$&'()*+;=%".contains(&b))
}

/// What a running download, unpack or install is doing (the Mods page asks while it waits), or nothing.
#[tauri::command]
fn mods_progress() -> Option<mod_install::Progress> {
    mod_install::progress()
}

#[tauri::command]
fn mods_cancel_install(session: String) {
    mod_install::cancel(&session);
}

#[tauri::command]
fn mods_open(app: AppHandle, target: String, folder: String) -> Result<(), String> {
    play::open_with_shell(&mods::dir_of(&mods_target(&app)?.checked(&target)?, &folder)?)
}

#[tauri::command]
fn open_setup_log(app: AppHandle) -> Result<(), String> {
    let cfg = load_config(&app);
    let repo = need_repo(&cfg)?;
    let log = if package_tools().is_some() { game_dir_of(&cfg, &repo).join("setup.log") } else { repo.join("work").join("setup.log") };
    if !log.is_file() {
        return Err("There is no setup log yet.".into());
    }
    play::open_with_shell(&log)
}

/// What the update check and Update answer under RecompLauncher.
const RECOMPLAUNCHER_UPDATES: &str = "RecompLauncher keeps ObeliskChamber up to date: update it there.";

#[tauri::command]
async fn check_update(app: AppHandle) -> Result<update::Check, String> {
    if NATIVE { return Err(native::UPDATES.into()); }
    if under_recomplauncher() {
        return Err(RECOMPLAUNCHER_UPDATES.into());
    }
    // FEFW_LAUNCHER_PRETEND_VERSION: test the update path against the published release from an older-looking launcher
    let current = std::env::var("FEFW_LAUNCHER_PRETEND_VERSION").ok().filter(|v| update::parse_version(v).is_some()).unwrap_or_else(|| update::BUILD_ID.map(String::from).unwrap_or_else(|| app.package_info().version.to_string()));
    let package = package_tools().is_some();
    tauri::async_runtime::spawn_blocking(move || update::check(&current, package)).await.map_err(|e| e.to_string())?
}

#[tauri::command]
fn update_status(state: State<Arc<update::Shared>>) -> update::Status {
    let mut s = state.status.lock().unwrap().clone();
    if s.state.is_empty() {
        s.state = "idle".into();
    }
    s
}

fn cleanup_when_idle(install: &Path) -> Result<(), String> {
    let Ok(_lease) = reserve(install) else { return Ok(()) };
    update::cleanup(install)
}

#[tauri::command]
fn start_update(
    app: AppHandle,
    state: State<Arc<update::Shared>>,
    setup_state: State<Arc<setup::Shared>>,
    play_state: State<play::PlayState>,
    release: update::Release,
) -> Result<(), String> {
    if NATIVE { return Err(native::UPDATES.into()); }
    if under_recomplauncher() {
        return Err(RECOMPLAUNCHER_UPDATES.into());
    }
    if package_tools().is_none() {
        return Err("Updates are for the release package. In a checkout, use git.".into());
    }
    if release.asset_url.is_empty() {
        return Err(format!("Release {} has no package for this system yet.", release.version));
    }
    if setup_state.progress.lock().unwrap().state == "running" {
        return Err("Setup is running. Wait for it or pause it first.".into());
    }
    let st = play_state.0.lock().unwrap().state.clone();
    if st == "running" || st == "building" || saves::game_running_anywhere() {
        return Err("The game is running. Close it first.".into());
    }
    let install = exe_dir();
    let lease = reserve(&install)?;
    {
        let mut s = state.status.lock().unwrap();
        if s.state == "running" {
            return Err("An update is already running.".into());
        }
        *s = update::Status { state: "running".into(), phase: "download".into(), message: "Starting".into(), version: release.version.clone(), ..Default::default() };
    }
    let cfg = load_config(&app);
    let game_dir = repo_of(&cfg).map(|r| game_dir_of(&cfg, &r)).unwrap_or_else(|| install.clone());
    let shared = state.inner().clone();
    shared.cancel.store(false, Ordering::SeqCst);
    std::thread::spawn(move || {
        let a = app.clone();
        let emit = move |s: update::Status| {
            let _ = a.emit("update-status", s);
        };
        let run = update::Run { shared: &shared, install, game_dir, emit: &emit };
        let end = match run.run(&release) {
            Ok(s) => s,
            Err(e) => update::Status { state: "error".into(), message: e, version: release.version.clone(), ..Default::default() },
        };
        drop(lease);
        *shared.status.lock().unwrap() = end.clone();
        let _ = app.emit("update-status", end);
    });
    Ok(())
}

#[tauri::command]
fn cancel_update(state: State<Arc<update::Shared>>) {
    state.cancel.store(true, Ordering::SeqCst);
}

/// Starts the (new) launcher from the install folder and closes this one.
#[tauri::command]
fn restart_launcher(app: AppHandle) -> Result<(), String> {
    let exe = match std::env::var_os("APPIMAGE") {
        Some(a) if !cfg!(windows) => PathBuf::from(a),
        // the launcher in the install folder: under its name, or the old one when the package is from before the rename
        _ => {
            let ext = if cfg!(windows) { ".exe" } else { "" };
            let new = exe_dir().join(format!("ObeliskChamber-launcher{ext}"));
            let old = exe_dir().join(format!("fefw-launcher{ext}"));
            if !new.is_file() && old.is_file() { old } else { new }
        }
    };
    let mut c = std::process::Command::new(&exe);
    setup::host_env(&mut c); // not this AppImage's environment: its mount goes away when this launcher exits
    // the new launcher waits for this one to end first: one launcher runs at a time (single instance, main), and a second one that
    // starts while this one still runs would only bring this window forward and end
    c.arg(RESTARTED_FROM).arg(std::process::id().to_string());
    c.current_dir(exe_dir()).spawn().map_err(|e| format!("cannot start {}: {e}", exe.display()))?;
    app.exit(0);
    Ok(())
}

const RESTARTED_FROM: &str = "--restarted-from";

/// Started by restart_launcher: waits up to 15 s for the launcher that started this one to end (a check that cannot tell counts as
/// still running).
fn wait_for_previous(args: &[String]) {
    let Some(pid) = args.iter().position(|a| a == RESTARTED_FROM).and_then(|i| args.get(i + 1)).and_then(|p| p.parse::<u32>().ok()) else { return };
    let end = std::time::Instant::now() + std::time::Duration::from_secs(15);
    while std::time::Instant::now() < end {
        if pid_alive(pid) == Some(false) {
            return;
        }
        std::thread::sleep(std::time::Duration::from_millis(100));
    }
}

/// Whether process `pid` still runs. None: cannot tell.
fn pid_alive(pid: u32) -> Option<bool> {
    #[cfg(windows)]
    {
        use std::os::windows::process::CommandExt;
        let out = std::process::Command::new("tasklist.exe")
            .args(["/NH", "/FO", "CSV", "/FI", &format!("PID eq {pid}")])
            .creation_flags(0x0800_0000) // CREATE_NO_WINDOW
            .output()
            .ok()
            .filter(|o| o.status.success())?;
        Some(String::from_utf8_lossy(&out.stdout).contains(&format!("\"{pid}\"")))
    }
    #[cfg(not(windows))]
    {
        // a process that has ended but was not reaped yet (state Z) has ended
        match fs::read_to_string(format!("/proc/{pid}/stat")) {
            Ok(st) => Some(!st.rsplit_once(')').is_some_and(|(_, rest)| rest.trim_start().starts_with('Z'))),
            Err(e) if e.kind() == std::io::ErrorKind::NotFound => Some(false),
            Err(_) => None,
        }
    }
}

fn main() {
    let args: Vec<String> = std::env::args().skip(1).collect();
    if args.first().is_some_and(|a| a == preflight::PROBE_ARG) {
        preflight::probe_main();
        return;
    }
    if prepare::wanted(&args) {
        std::process::exit(prepare::run(&args));
    }
    if prepare::play_wanted(&args) {
        std::process::exit(prepare::play(&args));
    }
    wait_for_previous(&args);
    // The GUI is the only entry point that needs WebView2. Provision it
    // before Tauri or any worker threads can start creating windows.
    #[cfg(windows)]
    if !webview2::prepare() {
        std::process::exit(1);
    }
    tauri::Builder::default()
        // One launcher at a time: a second start brings this window forward and ends. Two windows would edit the same ini, saves and
        // mods folder, and each would take the other's mod installs in progress for leftovers (mod_install.rs clean_stale). First
        // plugin, as the plugin asks.
        .plugin(tauri_plugin_single_instance::init(|app, _args, _cwd| {
            if let Some(w) = app.get_webview_window("main") {
                let _ = w.unminimize();
                let _ = w.show();
                let _ = w.set_focus();
            }
        }))
        .plugin(tauri_plugin_dialog::init())
        // After the single-instance plugin, so only the one launcher that runs does this: an update that never ended is undone
        // (update::cleanup). When that fails, Play and Set up refuse with its message (unfinished_update) and About shows it.
        .setup(|app| {
            // Work areas and the decorated frame are in physical pixels, even on a scaled desktop.
            if let Some(w) = app.get_webview_window("main") {
                if let (Ok(Some(monitor)), Ok(outer), Ok(inner)) = (w.current_monitor(), w.outer_size(), w.inner_size()) {
                    let area = monitor.work_area();
                    if outer.width > area.size.width || outer.height > area.size.height {
                        let width = outer.width.min(area.size.width);
                        let height = outer.height.min(area.size.height);
                        let _ = w.set_size(tauri::PhysicalSize::new(
                            width.saturating_sub(outer.width.saturating_sub(inner.width)),
                            height.saturating_sub(outer.height.saturating_sub(inner.height)),
                        ));
                        let _ = w.set_position(tauri::PhysicalPosition::new(
                            area.position.x + ((area.size.width - width) / 2) as i32,
                            area.position.y + ((area.size.height - height) / 2) as i32,
                        ));
                    }
                }
            }
            if package_tools().is_some() {
                // a Rebuild whose Set up was ended by closing the launcher: the old build record goes back (setup::settle_rebuild)
                let cfg = load_config(app.handle());
                if let Ok(_lease) = reserve_game(&cfg) {
                    if let Ok(out) = nup_dir(&cfg) {
                        if let Err(e) = nup::recover(&cfg, &out) { eprintln!("{e}"); }
                    }
                    if let Ok(p) = paths(&cfg) { setup::settle_rebuild(&p); }
                }
                if NATIVE { return Ok(()); }
                if let Err(e) = cleanup_when_idle(&exe_dir()) {
                    let st = app.state::<Arc<update::Shared>>();
                    *st.status.lock().unwrap() = update::Status { state: "error".into(), message: e.clone(), ..Default::default() };
                    *st.unfinished.lock().unwrap() = Some(e);
                }
            }
            Ok(())
        })
        .manage(play::PlayState::default())
        .manage(Arc::new(setup::Shared::default()))
        .manage(Arc::new(update::Shared::default()))
        .on_window_event(|window, event| {
            // closing the window pauses a running setup rather than leaving its compilers behind
            if let tauri::WindowEvent::Destroyed = event {
                let st = window.state::<Arc<setup::Shared>>();
                st.cancel.store(true, Ordering::SeqCst);
                setup::kill_tree(st.pid.load(Ordering::SeqCst));
            }
        })
        .invoke_handler(tauri::generate_handler![
            launcher_ready,
            get_config,
            make_bug_report,
            rebuild_game_code,
            save_config,
            get_overview,
            read_game_layout,
            pick_folder,
            pick_nup,
            import_nup,
            validate_dump,
            save_dump,
            read_settings,
            gpu_status,
            write_settings,
            upscaler_files,
            setup_status,
            start_setup,
            cancel_setup,
            play,
            build_pipelines,
            skip_pipelines,
            game_status,
            run_mods,
            open_run_mods,
            steam_status,
            add_to_steam,
            open_game_file,
            open_game_dir,
            open_mods_dir,
            saves_info,
            saves_backup_now,
            saves_restore,
            saves_pick_import,
            saves_import,
            saves_open_backups,
            mods_list,
            mods_set_parts,
            mods_switch_all,
            mods_reorder,
            mods_delete,
            mods_open,
            trinity_status,
            trinity_check,
            trinity_update,
            mods_pick_archive,
            mods_pick_folder,
            mods_inspect,
            mods_install,
            mods_install_replaces,
            mods_cancel_install,
            mods_progress,
            mods_browse,
            mods_browse_detail,
            mods_download,
            mods_cancel_download,
            mods_open_page,
            open_setup_log,
            check_update,
            update_status,
            start_update,
            cancel_update,
            restart_launcher,
            locale::list_locales,
            locale::read_locale,
        ])
        .run(tauri::generate_context!())
        .expect("error while running the launcher");
}

#[cfg(test)]
mod tests {
    use super::{page_url_ok, reserve, fs, PathBuf};

    #[test]
    fn steam_mount_advice_includes_the_update_drive() {
        let p = crate::setup::Paths {
            repo: "/home/me".into(), game_dir: "/home/me/game".into(), romfs: "/home/me/base".into(),
            romfs_patch: Some("/other/update".into()), exefs: "/home/me/code".into(), base_exefs: None,
            dlc: None, build: String::new(), package: None, lighting_edit: false,
        };
        let reads = super::steam_reads(&p);
        let mounts = crate::play::container_mounts(&reads, Some(std::path::Path::new("/home/me"))).unwrap();
        assert!(mounts.contains("/other/update"));
    }

    #[test]
    fn an_unknown_version_is_not_an_install_target() {
        let dest = super::ModsTarget { game: "g".into(), root: "g/mods".into(), build: String::new(), prepared: String::new() };
        assert!(super::version_name(&dest.build).is_empty());
        let shown = dest.key();
        assert_eq!(dest.install_root(&shown).unwrap_err(), "Choose your game files first.");
    }

    #[test]
    fn a_changed_header_invalidates_a_mod_confirmation() {
        let mut dest = super::ModsTarget { game: "g".into(), root: "g/mods-131072".into(), build: "old".into(), prepared: "old".into() };
        let shown = dest.key();
        dest.prepared.clear();
        assert!(dest.checked(&shown).is_err());
    }

    #[test]
    fn play_can_use_read_only_folders_but_never_ignores_contention() {
        use std::io::ErrorKind::*;
        for kind in [PermissionDenied, ReadOnlyFilesystem] {
            assert!(super::lock_optional(&kind.into(), true));
            assert!(!super::lock_optional(&kind.into(), false));
        }
        for playing in [false, true] {
            assert!(super::lock_optional(&Unsupported.into(), playing));
            assert!(!super::lock_optional(&WouldBlock.into(), playing));
        }
    }

    #[test]
    fn game_folder_lock_is_exclusive_and_released_on_process_exit() {
        const CHILD: &str = "OBC_LOCK_TEST_DIR";
        if let Some(dir) = std::env::var_os(CHILD) {
            let dir = PathBuf::from(dir);
            if dir.join("held").exists() {
                assert!(reserve(&dir).unwrap_err().contains("Wait until"));
            } else {
                let _lease = reserve(&dir).unwrap();
                std::process::exit(0); // skip Drop
            }
            return;
        }
        let dir = std::env::temp_dir().join(format!("oc-lock-{}", std::process::id()));
        let held = reserve(&dir).unwrap();
        assert!(super::reserve_play(&dir, true).unwrap_err().contains("still running"));
        assert!(super::reserve_play(&dir, false).unwrap_err().contains("Wait until"));
        assert!(reserve(&dir).is_err());
        assert!(super::reserve_folder(&dir, true).is_err());
        drop(reserve(&dir.join("other")).unwrap());
        let child = || std::process::Command::new(std::env::current_exe().unwrap())
            .arg("game_folder_lock_is_exclusive").env(CHILD, &dir).status().unwrap().success();
        fs::write(dir.join("held"), "").unwrap();
        assert!(child());
        fs::remove_file(dir.join("held")).unwrap();
        drop(held);
        assert!(child());
        drop(reserve(&dir).unwrap());
        fs::remove_dir_all(dir).unwrap();
    }

    #[test]
    fn nintendo_buttons_are_opt_in_and_survive_a_restart() {
        let mut cfg: super::Config = serde_json::from_str("{}").unwrap();
        assert!(!cfg.nintendo_buttons);
        cfg.nintendo_buttons = true;
        let saved = serde_json::to_string(&cfg).unwrap();
        assert!(serde_json::from_str::<super::Config>(&saved).unwrap().nintendo_buttons);
    }

    #[test]
    fn a_transient_read_error_cannot_reset_settings_after_a_pipeline_build() {
        use super::{read_config, remember_pipeline};
        use std::fs;
        let d = std::env::temp_dir().join(format!("oc-pipeline-config-{}", std::process::id()));
        fs::create_dir_all(&d).unwrap();
        let path = d.join("launcher.json");
        let original = r#"{"game_dir":"keep", "pipelines_driver":"old"}"#;
        fs::write(&path, original).unwrap();
        let first = std::cell::Cell::new(true);
        remember_pipeline(&path, Some("new".into()), 42, |p| {
            if first.replace(false) { Err("busy".into()) } else { read_config(p) }
        });
        assert_eq!(fs::read_to_string(&path).unwrap(), original);
        remember_pipeline(&path, None, 42, read_config);
        let saved = read_config(&path).unwrap();
        assert_eq!(saved.game_dir, "keep");
        assert_eq!(saved.pipelines_driver, "old");
        assert_eq!(saved.pipelines_cold_log, 42);
        remember_pipeline(&path, Some("new".into()), 42, read_config);
        let saved = read_config(&path).unwrap();
        assert_eq!(saved.game_dir, "keep");
        assert_eq!(saved.pipelines_driver, "new");
        let _ = fs::remove_dir_all(d);
    }

    #[test]
    fn failed_recovery_write_releases_only_its_own_slot() {
        use std::io::Write;
        let bad = std::env::temp_dir().join(format!("launcher-{}.json.bad", std::process::id()));
        assert!(super::create_recovery(&bad, |file| {
            file.write_all(b"partial")?;
            Err(std::io::Error::other("write failed"))
        }).is_err());
        assert!(!bad.exists());
        std::fs::write(&bad, b"original").unwrap();
        assert!(super::create_recovery(&bad, |_| panic!("must not overwrite")).is_err());
        assert_eq!(std::fs::read(&bad).unwrap(), b"original");
        std::fs::remove_file(bad).unwrap();
    }

    #[test]
    fn a_broken_launcher_json_is_kept_before_defaults_stand_in() {
        use super::read_config;
        use std::fs;
        let d = std::env::temp_dir().join(format!("oc-launcher-json-{}", std::process::id()));
        fs::create_dir_all(&d).unwrap();
        let path = d.join("launcher.json");
        fs::write(&path, "{ \"game_dir\": ").unwrap();
        assert!(read_config(&path).is_ok());
        assert_eq!(fs::read_to_string(d.join("launcher.json.bad")).unwrap(), "{ \"game_dir\": ");
        for i in 2..=9 {
            let broken = format!("broken {i}");
            fs::write(&path, &broken).unwrap();
            assert!(read_config(&path).is_ok());
            assert!(read_config(&path).is_ok());
            assert_eq!(fs::read_to_string(d.join(format!("launcher.json.bad{i}"))).unwrap(), broken);
        }
        fs::write(&path, "tenth").unwrap();
        assert!(read_config(&path).is_err());
        assert_eq!(fs::read_to_string(d.join("launcher.json.bad")).unwrap(), "{ \"game_dir\": ");
        assert_eq!(fs::read_to_string(d.join("launcher.json.bad9")).unwrap(), "broken 9");
        // there but unreadable (a folder in its place): an error, so nothing is written over it
        fs::remove_file(&path).unwrap();
        fs::create_dir(&path).unwrap();
        assert!(read_config(&path).is_err());
        let _ = fs::remove_dir_all(&d);
    }

    #[test]
    fn only_plain_https_pages_open() {
        assert!(page_url_ok("https://gamebanana.com/mods/501234"));
        assert!(page_url_ok("https://example.org/a?b=1&c=%20#x"));
        assert!(!page_url_ok("http://gamebanana.com/mods/1"));
        assert!(!page_url_ok("https://"));
        assert!(!page_url_ok("https://a.com/x,/select,C:\\Windows"));
        assert!(!page_url_ok("https://a.com/x \"y\""));
        assert!(!page_url_ok("https://a.com/x\\y"));
    }

    #[test]
    #[cfg(target_os = "linux")]
    fn an_appimage_unpacked_by_recomplauncher_finds_its_package() {
        let d = std::env::temp_dir().join(format!("oc-unpacked-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&d);
        assert_eq!(super::unpacked_package(false, Some(d.clone())), None); // not the package (yet)
        std::fs::create_dir_all(d.join("tools").join("build")).unwrap();
        std::fs::write(d.join("tools").join("build").join("fefw_build.py"), "").unwrap();
        assert_eq!(super::unpacked_package(false, Some(d.clone())), Some(d.clone()));
        assert_eq!(super::unpacked_package(true, Some(d.clone())), None); // a mounted AppImage: APPIMAGE decides
        assert_eq!(super::unpacked_package(false, None), None);
        let _ = std::fs::remove_dir_all(&d);
    }
}
