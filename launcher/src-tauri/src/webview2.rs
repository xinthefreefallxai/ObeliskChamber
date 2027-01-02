// SPDX-License-Identifier: GPL-3.0-or-later
//! The Windows GUI needs WebView2 before Tauri can show its first window.
//! Keep the fixed runtime private to the Wine prefix, outside the game and updater.
use std::fs;
use std::io::{BufRead, BufReader};
use std::path::Path;
use std::process::Stdio;
use std::sync::mpsc;
use std::time::Duration;
use windows::core::{w, HSTRING};
use windows::Win32::System::Com::{
    CoCreateInstance, CoInitializeEx, CoUninitialize, CLSCTX_INPROC_SERVER, COINIT_APARTMENTTHREADED,
};
use windows::Win32::UI::Shell::{CLSID_ProgressDialog, IProgressDialog, PROGDLG_NOTIME};
use windows::Win32::UI::WindowsAndMessaging::{MessageBoxW, IDRETRY, MB_ICONERROR, MB_RETRYCANCEL};

mod feed;
mod state;
use feed::Release;
use state::State;
use std::path::PathBuf;
use std::sync::{Mutex, OnceLock};

const OVERRIDE: &str = "WEBVIEW2_BROWSER_EXECUTABLE_FOLDER";

pub(crate) fn wine() -> bool {
    use windows_sys::Win32::System::LibraryLoader::{GetModuleHandleW, GetProcAddress};
    // SAFETY: both strings are terminated. Only inspect the already loaded ntdll.
    unsafe {
        let dll = GetModuleHandleW(w!("ntdll.dll").as_ptr());
        !dll.is_null() && GetProcAddress(dll, c"wine_get_version".as_ptr().cast()).is_some()
    }
}

fn complete(dir: &Path) -> bool {
    let Ok(bytes) = fs::read(dir.join("complete.json")) else { return false };
    let Ok(files) = serde_json::from_slice::<std::collections::HashMap<String, u64>>(&bytes) else { return false };
    ["msedgewebview2.exe", "msedge.dll", "icudtl.dat"].iter().all(|name| files.get(*name).is_some_and(|n| *n > 0))
        && files.iter().all(|(name, size)| {
            Path::new(name).components().all(|c| matches!(c, std::path::Component::Normal(_)))
                && dir.join(name).metadata().is_ok_and(|f| f.is_file() && f.len() == *size)
        })
}

// Wine's shell supplies this dialog even before a WebView exists.
fn with_progress<T>(run: impl FnOnce(Option<&IProgressDialog>) -> T) -> T {
    // SAFETY: create, use and release the COM object in this apartment, before Tauri starts.
    unsafe {
        if CoInitializeEx(None, COINIT_APARTMENTTHREADED).is_err() {
            return run(None);
        }
        let dialog: Option<IProgressDialog> = CoCreateInstance(&CLSID_ProgressDialog, None, CLSCTX_INPROC_SERVER).ok();
        if let Some(d) = &dialog {
            let _ = d.SetTitle(w!("Obelisk Chamber"));
            let _ = d.SetLine(1, w!("Setting up Microsoft WebView2 for Proton"), false, None);
            let _ = d.SetLine(2, w!("Preparing the download..."), false, None);
            let _ = d.StartProgressDialog(None, None, PROGDLG_NOTIME, None);
        }
        let result = run(dialog.as_ref());
        if let Some(d) = dialog {
            let _ = d.StopProgressDialog();
        }
        CoUninitialize();
        result
    }
}

fn helper(tools: &Path) -> std::process::Command {
    let python = crate::setup::package_python(tools);
    let mut cmd = crate::setup::python_cmd(&python);
    crate::setup::quiet(&mut cmd);
    cmd.arg("-B").arg(python.with_file_name("provision_webview2.py")).stdin(Stdio::null());
    cmd
}

// None means the player cancelled. Poll independently of network reads so
// Cancel also works while a connection is stalled.
fn provision(
    work: &Path,
    tools: &Path,
    release: &Release,
    dialog: Option<&IProgressDialog>,
) -> Result<Option<()>, String> {
    let mut child = helper(tools)
        .arg(work)
        .arg(&release.version)
        .arg(&release.url)
        .arg(release.size.to_string())
        .arg(&release.sha256)
        .stdout(Stdio::piped())
        .stderr(Stdio::piped())
        .spawn()
        .map_err(|e| format!("Could not start the bundled Python. Extract the full Windows zip again.\n{e}"))?;
    crate::prepare::end_with_us(&child);
    let stdout = child.stdout.take().unwrap();
    let (send, recv) = mpsc::channel();
    std::thread::spawn(move || {
        for line in BufReader::new(stdout).lines().map_while(Result::ok) {
            if send.send(line).is_err() {
                break;
            }
        }
    });
    loop {
        // SAFETY: the dialog remains alive in the calling apartment throughout this loop.
        if dialog.is_some_and(|d| unsafe { d.HasUserCancelled().as_bool() }) {
            let _ = child.kill();
            let _ = child.wait();
            return Ok(None);
        }
        match recv.recv_timeout(Duration::from_millis(100)) {
            Ok(line) => {
                if let (Some(d), Some((pct, text))) = (dialog, line.split_once(' ')) {
                    unsafe {
                        let _ = d.SetLine(2, &HSTRING::from(text), false, None);
                        let _ = d.SetProgress(pct.parse().unwrap_or(0), 100);
                    }
                }
            }
            Err(mpsc::RecvTimeoutError::Timeout) => continue,
            Err(mpsc::RecvTimeoutError::Disconnected) => break,
        }
    }
    let out = child.wait_with_output().map_err(|e| e.to_string())?;
    if !out.status.success() {
        return Err(String::from_utf8_lossy(&out.stderr).trim().to_owned());
    }
    Ok(Some(()))
}

fn install(root: &Path, tools: &Path, release: &Release, dialog: Option<&IProgressDialog>) -> Result<bool, String> {
    let dir = root.join(&release.version);
    if complete(&dir) {
        return Ok(true);
    }
    let work = root.join("installing");
    fs::create_dir(&work).map_err(|e| e.to_string())?;
    let result = (|| {
        if provision(&work, tools, release, dialog)?.is_none() {
            return Ok(false);
        }
        let staged = work.join("runtime");
        if !complete(&staged) {
            return Err("The extracted WebView2 runtime is incomplete.".to_string());
        }
        if dir.exists() {
            fs::rename(&dir, work.join("old")).map_err(|e| e.to_string())?;
        }
        fs::rename(staged, &dir).map_err(|e| format!("Could not install WebView2 in {}.\n{e}", dir.display()))?;
        Ok(true)
    })();
    let _ = fs::remove_dir_all(work);
    result
}

struct Session {
    root: PathBuf,
    tools: PathBuf,
    running: String,
    state: State,
}

static STARTING: Mutex<Option<Session>> = Mutex::new(None);
// Tauri redirects a second start to the existing window *after* prepare().
// Do not consume a pending trial in that short-lived process.
static OWNER: OnceLock<crate::Lease> = OnceLock::new();

fn now() -> u64 {
    std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).unwrap_or_default().as_secs()
}

fn start(root: &Path, tools: &Path) -> Result<bool, String> {
    let lease = match crate::reserve(root) {
        Ok(lock) => lock,
        Err(e) => {
            // Another window may still be downloading. Its active runtime is safe to use.
            let active = State::load(root).active;
            if active.is_empty() || !complete(&root.join(&active)) {
                return Err(e);
            }
            std::env::set_var(OVERRIDE, root.join(active));
            return Ok(true);
        }
    };
    // A killed downloader can leave a partial CAB. Only the prefix owner
    // can clean it, and a cleanup problem must not block a cached launch.
    let _ = fs::remove_dir_all(root.join("installing"));
    let mut state = State::load(root);
    let running = if let Some(v) = state.select(root)? {
        v
    } else {
        // No usable runtime. Prefer the current signed feed in case the pinned
        // Microsoft URL has expired. A feed outage cannot prevent bootstrap.
        let installed = with_progress(|dialog| -> Result<bool, String> {
            let release = feed::latest(tools).unwrap_or_else(|_| feed::bundled());
            if dialog.is_some_and(|d| unsafe { d.HasUserCancelled().as_bool() }) {
                return Ok(false);
            }
            if !install(root, tools, &release, dialog)? {
                return Ok(false);
            }
            state.active = release.version;
            state.checked = now();
            Ok(true)
        })?;
        if !installed {
            return Ok(false);
        }
        state.save(root)?;
        state.active.clone()
    };
    std::env::set_var(OVERRIDE, root.join(&running));
    let _ = OWNER.set(lease);
    *STARTING.lock().unwrap() = Some(Session { root: root.into(), tools: tools.into(), running, state });
    Ok(true)
}

impl Session {
    fn refresh(mut self, enabled: bool) -> Result<(), String> {
        self.state.confirm(&self.root, &self.running)?;
        if !enabled || !self.state.due(now()) {
            return Ok(());
        }
        // Throttle unavailable feeds too. A half-downloaded CAB must not cause
        // a new large transfer on every launch.
        self.state.checked = now();
        self.state.save(&self.root)?;
        let release = feed::latest(&self.tools)?;
        if self.state.accepts(&release.version) && install(&self.root, &self.tools, &release, None)? {
            self.state.pending = release.version;
            self.state.save(&self.root)?;
        }
        Ok(())
    }
}

pub fn ready(enabled: impl FnOnce() -> bool) {
    if let Some(session) = STARTING.lock().unwrap().take() {
        let enabled = enabled();
        std::thread::spawn(move || {
            if let Err(e) = session.refresh(enabled) {
                eprintln!("WebView2: {e}");
            }
        });
    }
}

pub fn prepare() -> bool {
    if !wine() || std::env::var_os(OVERRIDE).is_some_and(|v| !v.is_empty()) || tauri::webview_version().is_ok() {
        return true;
    }
    let Some(tools) = crate::package_tools() else { return true };
    let Some(local) = std::env::var_os("LOCALAPPDATA").filter(|v| !v.is_empty()) else { return true };
    let root = Path::new(&local).join("ObeliskChamber").join("WebView2");
    loop {
        match start(&root, &tools) {
            Ok(ok) => return ok,
            Err(e) => {
                let msg = format!("Obelisk Chamber could not set up Microsoft WebView2 for Proton.\n\n{e}\n\nCheck your connection and free disk space, then retry. For offline use, set {OVERRIDE} to an extracted x64 WebView2 runtime.");
                if unsafe {
                    MessageBoxW(None, &HSTRING::from(msg), w!("Obelisk Chamber"), MB_ICONERROR | MB_RETRYCANCEL)
                } != IDRETRY
                {
                    return false;
                }
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn runtime_cache_requires_a_complete_extraction() {
        let root = std::env::temp_dir().join(format!("oc-webview2-{}", std::process::id()));
        fs::create_dir_all(root.join("locales")).unwrap();
        for name in ["msedgewebview2.exe", "msedge.dll", "icudtl.dat", "locales/en-US.pak"] {
            fs::write(root.join(name), b"ok").unwrap();
        }
        let marker = root.join("complete.json");
        fs::write(&marker, b"{}").unwrap();
        assert!(!complete(&root));
        fs::write(&marker, br#"{"msedgewebview2.exe":2,"msedge.dll":2,"icudtl.dat":2,"locales/en-US.pak":2}"#).unwrap();
        assert!(complete(&root));
        fs::write(root.join("locales/en-US.pak"), b"x").unwrap();
        assert!(!complete(&root));
        fs::remove_file(root.join("locales/en-US.pak")).unwrap();
        assert!(!complete(&root));
        fs::remove_dir_all(root).unwrap();
    }
}
