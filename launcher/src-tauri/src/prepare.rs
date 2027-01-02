// SPDX-License-Identifier: GPL-3.0-or-later
//! `ObeliskChamber-launcher.exe --prepare --game <dump folder or .nup>`: Set up without a window, for RecompLauncher
//! (recomplauncher.json at the top of the release; https://github.com/elripalda/RecompLauncher/blob/main/docs/DEVELOPERS.md).
//!
//! It does what the Setup page's Set up button does, then what Play does before it starts the game (ObeliskChamber.ini's paths). It never
//! asks anything: everything comes from the arguments. On stdout it prints `progress <0..1> <text>` lines, the format RecompLauncher
//! shows under its setup step. It exits 0 when the game is ready, and 1 with the reason as the last line otherwise, since that line is
//! what the player reads first.
//!
//! `--play` is RecompLauncher's start: ObeliskChamber.exe without a window, see play(). Without either the launcher starts as it
//! always has.

use super::{cpu, dump, exe_dir, jobs_of, nup, nup_dir, package_tools, paths, settings, setup, Config};
use std::io::Write;
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

/// True when the command line asks for the headless setup.
pub fn wanted(args: &[String]) -> bool {
    args.iter().any(|a| a == "--prepare")
}

/// The value of an option written as `--name value` or `--name=value`. None when it is missing or empty.
fn value(args: &[String], name: &str) -> Option<String> {
    let joined = format!("{name}=");
    for (i, a) in args.iter().enumerate() {
        let v = if a == name { args.get(i + 1).cloned() } else { a.strip_prefix(&joined).map(str::to_string) };
        if let Some(v) = v {
            let v = v.trim().to_string();
            return (!v.is_empty()).then_some(v);
        }
    }
    None
}

/// One line on stdout. A launcher built for the Windows subsystem has no console, but the pipe RecompLauncher gives it still works.
fn say(line: &str) {
    let mut out = std::io::stdout();
    let _ = writeln!(out, "{line}");
    let _ = out.flush();
}

fn progress(fraction: f64, text: &str) {
    say(&format!("progress {:.3} {}", fraction.clamp(0.0, 1.0), text));
}

/// The reason and the failure exit code. A reason of several lines (a step's message with the tail of its output) is printed whole,
/// then its first line again: RecompLauncher shows the last lines the step printed, and the player reads the last one first.
fn fail(reason: &str) -> i32 {
    let lines: Vec<&str> = reason.lines().map(str::trim).filter(|l| !l.is_empty()).collect();
    let Some(first) = lines.first() else {
        say("Set up did not finish. See setup.log in the game's folder.");
        return 1;
    };
    if lines.len() > 1 {
        for l in &lines {
            say(l);
        }
    }
    say(first);
    1
}

/// The launcher's own options that change what Set up builds (its Settings page: build processes) and the Linux runner `--play` uses, read from its launcher.json in the app config folder as Tauri keeps it, without Tauri. A player who uses both launchers
/// then gets the same build from either; without the file, the defaults.
fn launcher_options(cfg: &mut Config) {
    if crate::NATIVE {
        let Ok(text) = std::fs::read_to_string(crate::native::data_dir().join(crate::native::CONFIG)) else { return };
        let Ok(own) = serde_json::from_str::<Config>(&text) else { return };
        let dump = std::mem::take(&mut cfg.dump_dir);
        *cfg = own;
        if !dump.is_empty() { cfg.dump_dir = dump; }
        return;
    }
    const ID: &str = "io.github.goldoire.fefw-launcher";   // tauri.conf.json "identifier"
    let base = if cfg!(windows) {
        std::env::var_os("APPDATA").map(PathBuf::from)
    } else {
        std::env::var_os("XDG_CONFIG_HOME").map(PathBuf::from).or_else(|| std::env::var_os("HOME").map(|h| PathBuf::from(h).join(".config")))
    };
    let Some(file) = base.map(|b| b.join(ID).join("launcher.json")) else { return };
    let Ok(text) = std::fs::read_to_string(file) else { return };
    let Ok(own) = serde_json::from_str::<Config>(&text) else { return };
    cfg.jobs = own.jobs;
    cfg.runner = own.runner;
    // the Setup page's choices for a dump of more than one version: the version, and a patch dump's base game files (dump.rs)
    cfg.game_build = own.game_build;
    cfg.base_dump_dir = own.base_dump_dir;
}

/// Prints the last progress line again every few minutes while a step prints nothing (the lift of main runs for a long time without a
/// line): RecompLauncher stops a setup step that has been quiet for an hour.
struct Heartbeat {
    stop: Arc<AtomicBool>,
    th: Option<std::thread::JoinHandle<()>>,
}

impl Heartbeat {
    fn start(last: Arc<Mutex<(f64, String, Instant)>>) -> Heartbeat {
        let stop = Arc::new(AtomicBool::new(false));
        let flag = stop.clone();
        let th = std::thread::spawn(move || {
            while !flag.load(Ordering::SeqCst) {
                std::thread::sleep(Duration::from_secs(1));
                let mut l = last.lock().unwrap();
                if l.2.elapsed() >= Duration::from_secs(300) {
                    progress(l.0, &l.1);
                    l.2 = Instant::now();
                }
            }
        });
        Heartbeat { stop, th: Some(th) }
    }
}

impl Drop for Heartbeat {
    fn drop(&mut self) {
        self.stop.store(true, Ordering::SeqCst);
        if let Some(t) = self.th.take() {
            let _ = t.join();
        }
    }
}

fn is_nup(path: &Path) -> bool {
    path.is_file() && path.extension().is_some_and(|e| e.eq_ignore_ascii_case("nup"))
}

/// A .nup is unpacked as the Setup page's .nup button does (main.rs import_nup), into the same folder, and that folder is the dump.
/// A finished unpack of the same package is reused.
fn unpack(cfg: &Config, nup_file: &Path, share: f64) -> Result<PathBuf, String> {
    let out = nup_dir(cfg)?;
    let mut shown = -1.0f64;
    let mut on_file = |done: u64, total: u64, _file: &str| {
        if total == 0 {
            return;
        }
        let f = share * (done as f64 / total as f64).min(1.0);
        if f - shown >= 0.005 {
            shown = f;
            progress(f, "Unpacking your .nup package");
        }
    };
    let unpacked = nup::extract(cfg, nup_file, &out, &mut on_file, &|| false)?;
    if let Some(old) = unpacked.backup {
        say(&format!("Previous unpack kept in {old}. Files only there: {}", unpacked.extras.join(", ")));
    }
    Ok(out)
}

/// The headless setup. Returns the exit code.
pub fn run(args: &[String]) -> i32 {
    let Some(game) = value(args, "--game") else {
        return fail("No game files were given: --prepare needs --game <your dump folder or .nup file>.");
    };
    if let Some(why) = cpu::check() {
        return fail(&why);
    }
    #[cfg(target_os = "linux")]
    if crate::NATIVE && crate::native::running_in(&crate::native::data_dir()) {
        return fail("The game is running. Close it before Set up.");
    }
    let mut cfg = Config { dump_dir: game.clone(), ..Default::default() };
    launcher_options(&mut cfg);
    let _lease = match super::reserve_game(&cfg) {
        Ok(lease) => lease,
        Err(e) => return fail(&e),
    };
    if crate::saves::game_running_anywhere() {
        return fail("Wait until the game has finished, then try again.");
    }
    if let Err(e) = nup_dir(&cfg).and_then(|out| nup::recover(&cfg, &out)) {
        return fail(&e);
    }
    // a .nup takes the first tenth of the bar; setup the rest
    let mut start = 0.0f64;
    let given = PathBuf::from(&game);
    if is_nup(&given) {
        match unpack(&cfg, &given, 0.1) {
            Ok(dir) => cfg.dump_dir = dump::fwd(&dir),
            Err(e) => return fail(&e),
        }
        start = 0.1;
    }
    let p = match paths(&cfg) {
        Ok(p) => p,
        Err(e) => return fail(&e),
    };
    if let Err(e) = crate::native::preflight(&p) {
        return fail(&e);
    }
    // each update's own saves and mods (layout.rs): the folders of the layout before change once, before Set up reads the mods
    match crate::saves::flip_folders_or_stop(&p.game_dir) {
        Ok(lines) => lines.iter().for_each(|l| say(l)),
        Err(e) => return fail(&e),
    }

    // A new release runs this step again: when the game in the folder is already built for it, there is nothing to do but the paths
    // (unless the lighting edit's tools failed last time: then Set up runs, and only that step has work).
    if setup::ready_to_start(&p).unwrap_or(false) && !setup::lighting_retry_pending(&p) {
        if let Err(e) = play_paths(&p, &cfg) {
            return fail(&e);
        }
        progress(1.0, "Already built");
        return 0;
    }

    let shared = Arc::new(setup::Shared::default());
    *shared.progress.lock().unwrap() = setup::Progress { state: "running".into(), ..Default::default() };
    shared.cancel.store(false, Ordering::SeqCst);
    // the bar moves one share per step still to do, and within a step by its own count where it has one
    let todo = setup::steps(&p, None).iter().filter(|s| s.state != "done").count().max(1) as f64;
    // (the step being run, how many steps have started, the last fraction printed, the last text printed)
    let seen: Mutex<(String, usize, f64, String)> = Mutex::new((String::new(), 0, start, String::new()));
    // the last line printed and when, for the heartbeat
    let last = Arc::new(Mutex::new((start, "Starting".to_string(), Instant::now())));
    let _beat = Heartbeat::start(last.clone());
    let emit = |pr: setup::Progress| {
        let mut s = seen.lock().unwrap();
        if s.0 != pr.step {
            s.0 = pr.step.clone();
            s.1 += 1;
        }
        let within = if pr.total > 0 { (pr.done as f64 / pr.total as f64).min(1.0) } else { 0.0 };
        let steps_before = s.1.saturating_sub(1) as f64;
        let f = start + (1.0 - start) * ((steps_before + within) / todo).min(1.0);
        let text = pr.message.lines().map(str::trim).find(|l| !l.is_empty()).unwrap_or(&pr.step).to_string();
        // a step's own count starts again in each of its phases (the build: verify, lift, compile, link): the bar never goes back
        let f = f.max(s.2);
        // every update would be thousands of lines during the lift: a new message, or half a percent more, is enough
        if text != s.3 || f - s.2 >= 0.005 {
            s.2 = f;
            s.3 = text.clone();
            progress(f, &text);
            *last.lock().unwrap() = (f, text, Instant::now());
        }
    };
    // the setup's own log lines (also in setup.log in the game folder): RecompLauncher keeps all the step printed for its Open Full Log
    let emit_log = |lines: Vec<String>| {
        for l in lines {
            say(&l);
        }
        last.lock().unwrap().2 = Instant::now();
    };
    let end = setup::run(&shared, &p, jobs_of(&cfg), &emit, &emit_log);
    if end.state == "cancelled" {
        // in the window this is a pause the player chose; here nothing asked for it
        return fail("Set up stopped before it finished. See setup.log in the game's folder.");
    }
    if end.state != "done" {
        return fail(if end.message.trim().is_empty() { "Set up did not finish. See setup.log in the game's folder." } else { &end.message });
    }
    if !setup::ready_to_start(&p).unwrap_or(false) {
        return fail("Set up ended, but the game is not ready. See setup.log in the game's folder.");
    }
    if let Err(e) = play_paths(&p, &cfg) {
        return fail(&e);
    }
    progress(1.0, "Ready to play");
    0
}

/// True when the command line asks for headless play: RecompLauncher's `start` (recomplauncher.json), so Play there starts a
/// program the release ships on every system (the launcher), never the window.
pub fn play_wanted(args: &[String]) -> bool {
    args.iter().any(|a| a == "--play")
}

/// `ObeliskChamber-launcher --play [game args]`: starts ObeliskChamber.exe in the package folder as the launcher's Play does (on Linux
/// through the runner: the launcher's runner setting, else Steam's Proton, umu-run or wine, with STEAM_COMPAT_MOUNTS for the dump),
/// waits for it and exits with its code. No window, no save backup (RecompLauncher makes its own), no pipeline build. The arguments
/// after --play go to the game. Returns the exit code.
pub fn play(args: &[String]) -> i32 {
    let Some(tools) = package_tools() else {
        return fail("--play runs from the release package (tools/build/fefw_build.py next to the launcher).");
    };
    let dir = if crate::NATIVE { crate::native::data_dir() } else { exe_dir() };
    let _lease = match super::reserve_play(&dir, crate::saves::game_running_anywhere()) {
        Ok(lease) => lease,
        Err(e) => return fail(&e),
    };
    let exe = dir.join(crate::GAME);
    if !exe.is_file() {
        if crate::NATIVE { return fail("The Linux game has not been built. Run Set up first."); }
        return fail("ObeliskChamber.exe is not built yet, or an antivirus removed it. Set the game up again.");
    }
    let mut cfg = Config::default();
    launcher_options(&mut cfg);
    if crate::NATIVE {   // a mod that cannot work here is named first: it also makes the build look out of date
        if let Err(e) = paths(&cfg).and_then(|p| crate::native::preflight(&p)) { return fail(&e); }
    }
    let Some((current, reason, _)) = setup::check_package(&tools, &dir, None) else {
        return fail("Could not check the installed build. Try again.");
    };
    if !current {
        return fail(&format!("{reason} Run Set up again before playing."));
    }
    if let Err(e) = crate::saves::recover(&dir) { return fail(&e); }
    if crate::NATIVE {
        let check = paths(&cfg).and_then(|p| {
            if !setup::complete(&p) {
                return Err("Run Set up again before playing this Linux build.".into());
            }
            settings::ensure_play_paths(&dir, &p)
        });
        if let Err(e) = check { return fail(&e); }
        if !cfg.no_save_backups && !crate::under_recomplauncher() {
            if let Err(e) = crate::saves::auto_backup(&dir, &exe, env!("CARGO_PKG_VERSION")) {
                eprintln!("saves: no backup before play: {e}");
            }
        }
    }
    let runner = match super::play::runner(&cfg.runner) {
        Ok(r) => r,
        Err(e) => return fail(&e),
    };
    let (mut cmd, run) = super::play::game_command(&exe, &dir, &exe_dir(), &runner);
    cmd.args(args.iter().filter(|a| *a != "--play"));
    // RecompLauncher's Stop ends the program it started, this one: the game goes with it, or it would play on unseen while
    // RecompLauncher backs the saves up
    #[cfg(target_os = "linux")]
    unsafe {
        use std::os::unix::process::CommandExt;
        cmd.pre_exec(|| {
            libc::prctl(libc::PR_SET_PDEATHSIG, libc::SIGTERM);
            Ok(())
        });
    }
    let started = std::time::SystemTime::now();
    let mut child = match cmd.spawn() {
        Ok(c) => c,
        Err(e) => return fail(&format!("{} could not be started: {e}", crate::GAME)),
    };
    #[cfg(windows)]
    end_with_us(&child);
    let (code, wait_err) = match child.wait() {
        Ok(s) => (s.code(), None),
        Err(e) => (None, Some(e.to_string())),
    };
    if code == Some(0) {
        return 0;
    }
    // RecompLauncher shows the last lines printed: why the game stopped, as the launcher's Play page says it
    let (_, _, message) = super::play::how_it_ended(&dir, &run, started, code, wait_err.as_deref());
    say(&message);
    code.unwrap_or(1)
}

/// Puts the game in a job object that ends it when this process ends (the job's last handle closes with it), as RecompLauncher's
/// Stop ends only the program it started. Best effort: without the job the game keeps running as before.
#[cfg(windows)]
pub(crate) fn end_with_us(child: &std::process::Child) {
    use std::os::windows::io::AsRawHandle;
    use windows_sys::Win32::System::JobObjects::{
        AssignProcessToJobObject, CreateJobObjectW, JobObjectExtendedLimitInformation, SetInformationJobObject, JOBOBJECT_EXTENDED_LIMIT_INFORMATION,
        JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE,
    };
    unsafe {
        let job = CreateJobObjectW(std::ptr::null(), std::ptr::null());
        if job.is_null() {
            return;
        }
        let mut info: JOBOBJECT_EXTENDED_LIMIT_INFORMATION = std::mem::zeroed();
        info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        let size = std::mem::size_of::<JOBOBJECT_EXTENDED_LIMIT_INFORMATION>() as u32;
        if SetInformationJobObject(job, JobObjectExtendedLimitInformation, &info as *const _ as *const _, size) != 0 {
            // the handle stays open for the life of this process on purpose
            AssignProcessToJobObject(job, child.as_raw_handle() as _);
        }
    }
}

/// What Play does before it starts ObeliskChamber.exe (ObeliskChamber.ini points at the game code, the dump, the mods and the caches),
/// with the paths inside the game folder written relative to it, so the folder can move (settings.rs relative_play_paths).
fn play_paths(p: &setup::Paths, cfg: &Config) -> Result<(), String> {
    if crate::NATIVE {
        let text = serde_json::to_string_pretty(cfg).map_err(|e| e.to_string())?;
        settings::write_atomic(&p.game_dir.join(crate::native::CONFIG), &text)?;
    }
    settings::ensure_play_paths(&p.game_dir, p)?;
    settings::relative_play_paths(&p.game_dir, p)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn args(list: &[&str]) -> Vec<String> {
        list.iter().map(|s| s.to_string()).collect()
    }

    #[test]
    fn prepare_is_found_anywhere_on_the_line() {
        assert!(wanted(&args(&["--game", "D:/dump", "--prepare"])));
        assert!(!wanted(&args(&["--game", "D:/dump"])));
    }

    #[test]
    fn a_value_follows_its_option() {
        assert_eq!(value(&args(&["--prepare", "--game", "D:/my dump"]), "--game").as_deref(), Some("D:/my dump"));
    }

    #[test]
    fn a_value_can_be_joined_with_equals() {
        assert_eq!(value(&args(&["--prepare", "--game=D:/dump.nup"]), "--game").as_deref(), Some("D:/dump.nup"));
    }

    #[test]
    fn an_empty_or_missing_value_is_none() {
        assert_eq!(value(&args(&["--prepare", "--game="]), "--game"), None);
        assert_eq!(value(&args(&["--prepare", "--game"]), "--game"), None);
        assert_eq!(value(&args(&["--prepare"]), "--game"), None);
    }

    #[test]
    fn a_similar_option_is_not_taken_for_it() {
        assert_eq!(value(&args(&["--gamedir=x"]), "--game"), None);
    }

    #[test]
    fn play_is_its_own_flag() {
        assert!(play_wanted(&args(&["--play"])));
        assert!(play_wanted(&args(&["--play", "--windowed"])));
        assert!(!play_wanted(&args(&["--prepare", "--game=D:/dump"])));
        assert!(!play_wanted(&args(&["--player"])));
    }
}
