// SPDX-License-Identifier: GPL-3.0-or-later
//! What Set up looks at or holds while it runs: the PC stays awake, and before the long build the player is warned about what would
//! only show after it (no Vulkan 1.3 graphics card, Windows Smart App Control, a missing Microsoft Visual C++ runtime). Warnings
//! only: none of them stops Set up.
//!
//! Keeping the PC awake during Set up: as fefw-recomp #54 does (idea; written from scratch).

use std::path::Path;
use std::process::{Command, Stdio};
use std::time::{Duration, Instant};

pub const WARN_NO_VULKAN: &str = "No graphics card with Vulkan 1.3 was found on this PC, and the game needs one. Set up goes on, but the game may not start: update the graphics driver first.";
pub const WARN_SMART_APP_CONTROL: &str = "Windows Smart App Control is on. It can block the programs Set up builds, which are not signed. If Set up or Play fails, look at Windows Security > App & browser control > Smart App Control.";
pub const WARN_VC_RUNTIME: &str = "The Microsoft Visual C++ runtime is missing, so Trinity Core and the lighting shader edit cannot run. Install it from https://aka.ms/vs/17/release/vc_redist.x64.exe and press Set up again.";

/// The launcher run as `<exe> --probe-vulkan`: prints the newest Vulkan version of any graphics card. A separate process, because
/// loading a graphics driver can crash, and that must not take the launcher (and Set up) with it.
pub const PROBE_ARG: &str = "--probe-vulkan";

/// Keeps the PC from going to sleep while it lives (the screen may still turn off; closing a lid still sleeps). Windows: the
/// request belongs to the thread that made it, so it is made and dropped on the thread that runs Set up. Linux: systemd-inhibit,
/// around a `cat` that ends when this process does. Where neither works, nothing happens.
pub struct KeepAwake {
    #[cfg(unix)]
    child: Option<std::process::Child>,
}

impl KeepAwake {
    #[cfg(windows)]
    pub fn new() -> Self {
        use windows_sys::Win32::System::Power::{SetThreadExecutionState, ES_CONTINUOUS, ES_SYSTEM_REQUIRED};
        // SAFETY: flags only, no pointers
        unsafe { SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED) };
        KeepAwake {}
    }

    #[cfg(unix)]
    pub fn new() -> Self {
        let mut c = Command::new("systemd-inhibit");
        c.args(["--no-ask-password", "--what=sleep:idle", "--who=ObeliskChamber", "--why=Set up is running", "--mode=block", "cat"]);
        crate::setup::host_env(&mut c);
        KeepAwake { child: c.stdin(Stdio::piped()).stdout(Stdio::null()).stderr(Stdio::null()).spawn().ok() }
    }

    #[cfg(not(any(windows, unix)))]
    pub fn new() -> Self {
        KeepAwake {}
    }
}

impl Drop for KeepAwake {
    fn drop(&mut self) {
        #[cfg(windows)]
        {
            use windows_sys::Win32::System::Power::{SetThreadExecutionState, ES_CONTINUOUS};
            // SAFETY: flags only, no pointers
            unsafe { SetThreadExecutionState(ES_CONTINUOUS) };
        }
        #[cfg(unix)]
        if let Some(mut c) = self.child.take() {
            drop(c.stdin.take()); // cat ends at the end of its input, and systemd-inhibit with it
            let _ = c.wait();
        }
    }
}

// ---- Vulkan --------------------------------------------------------------------------------------------------------------------

/// The newest Vulkan version (as VK_MAKE_API_VERSION packs it) of any graphics card: Ok(0) when the loader finds none,
/// Err when it cannot be asked.
fn newest_vulkan() -> Result<u32, ()> {
    use std::ffi::{c_char, c_void};
    #[repr(C)]
    struct AppInfo {
        s_type: i32,
        next: *const c_void,
        app_name: *const c_char,
        app_version: u32,
        engine_name: *const c_char,
        engine_version: u32,
        api_version: u32,
    }
    #[repr(C)]
    struct CreateInfo {
        s_type: i32,
        next: *const c_void,
        flags: u32,
        app: *const AppInfo,
        layer_count: u32,
        layers: *const *const c_char,
        ext_count: u32,
        exts: *const *const c_char,
    }
    type Instance = *mut c_void;
    type Gipa = unsafe extern "system" fn(Instance, *const c_char) -> Option<unsafe extern "system" fn()>;
    type Create = unsafe extern "system" fn(*const CreateInfo, *const c_void, *mut Instance) -> i32;
    type Enumerate = unsafe extern "system" fn(Instance, *mut u32, *mut *mut c_void) -> i32;
    type Properties = unsafe extern "system" fn(*mut c_void, *mut u64);
    type Destroy = unsafe extern "system" fn(Instance, *const c_void);

    let gipa: Gipa = load_loader().ok_or(())?;
    // SAFETY: the calls follow the Vulkan C ABI; each function pointer is checked before use and cast to its Vulkan signature
    unsafe {
        let create: Create = std::mem::transmute(gipa(std::ptr::null_mut(), c"vkCreateInstance".as_ptr()).ok_or(())?);
        let app = AppInfo {
            s_type: 0, // VK_STRUCTURE_TYPE_APPLICATION_INFO
            next: std::ptr::null(),
            app_name: std::ptr::null(),
            app_version: 0,
            engine_name: std::ptr::null(),
            engine_version: 0,
            api_version: (1 << 22) | (1 << 12), // 1.1: a 1.0-only loader refuses it, and has no 1.3 card anyway
        };
        let info = CreateInfo {
            s_type: 1, // VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO
            next: std::ptr::null(),
            flags: 0,
            app: &app,
            layer_count: 0,
            layers: std::ptr::null(),
            ext_count: 0,
            exts: std::ptr::null(),
        };
        let mut instance: Instance = std::ptr::null_mut();
        let r = create(&info, std::ptr::null(), &mut instance);
        if r == -9 {
            return Ok(0); // VK_ERROR_INCOMPATIBLE_DRIVER: no driver
        }
        if r != 0 {
            return Err(());
        }
        let enumerate: Enumerate = std::mem::transmute(gipa(instance, c"vkEnumeratePhysicalDevices".as_ptr()).ok_or(())?);
        let properties: Properties = std::mem::transmute(gipa(instance, c"vkGetPhysicalDeviceProperties".as_ptr()).ok_or(())?);
        let destroy: Destroy = std::mem::transmute(gipa(instance, c"vkDestroyInstance".as_ptr()).ok_or(())?);
        let mut n = 16u32;
        let mut devices = [std::ptr::null_mut::<c_void>(); 16];
        let r = enumerate(instance, &mut n, devices.as_mut_ptr());
        let mut newest = 0u32;
        if r >= 0 {
            for d in devices.iter().take(n as usize) {
                // VkPhysicalDeviceProperties is under 1 KiB and starts with apiVersion
                let mut props = [0u64; 512];
                properties(*d, props.as_mut_ptr());
                // deviceType 4 (the u32 at byte 16) is a software renderer: not a graphics card to play on
                if props[2] as u32 != 4 {
                    newest = newest.max(props[0] as u32);
                }
            }
        }
        destroy(instance, std::ptr::null());
        if r < 0 {
            Err(())
        } else {
            Ok(newest)
        }
    }
}

#[cfg(windows)]
fn load_loader() -> Option<unsafe extern "system" fn(*mut std::ffi::c_void, *const std::ffi::c_char) -> Option<unsafe extern "system" fn()>> {
    use windows_sys::Win32::System::LibraryLoader::{GetProcAddress, LoadLibraryExW, LOAD_LIBRARY_SEARCH_SYSTEM32};
    let name: Vec<u16> = "vulkan-1.dll\0".encode_utf16().collect();
    // SAFETY: name is NUL-terminated; the export has PFN_vkGetInstanceProcAddr's signature
    unsafe {
        let lib = LoadLibraryExW(name.as_ptr(), std::ptr::null_mut(), LOAD_LIBRARY_SEARCH_SYSTEM32);
        if lib.is_null() {
            return None;
        }
        GetProcAddress(lib, c"vkGetInstanceProcAddr".as_ptr().cast()).map(|f| std::mem::transmute(f))
    }
}

#[cfg(unix)]
fn load_loader() -> Option<unsafe extern "system" fn(*mut std::ffi::c_void, *const std::ffi::c_char) -> Option<unsafe extern "system" fn()>> {
    // SAFETY: a C string; the export has PFN_vkGetInstanceProcAddr's signature
    unsafe {
        let lib = libc::dlopen(c"libvulkan.so.1".as_ptr(), libc::RTLD_NOW);
        if lib.is_null() {
            return None;
        }
        let f = libc::dlsym(lib, c"vkGetInstanceProcAddr".as_ptr());
        (!f.is_null()).then(|| std::mem::transmute(f))
    }
}

#[cfg(not(any(windows, unix)))]
fn load_loader() -> Option<unsafe extern "system" fn(*mut std::ffi::c_void, *const std::ffi::c_char) -> Option<unsafe extern "system" fn()>> {
    None
}

/// `--probe-vulkan` (main.rs): the line the parent reads, "vulkan <major> <minor>", or nothing when it cannot be told. On Windows a
/// missing vulkan-1.dll means no graphics driver installed Vulkan, so it counts as none.
pub fn probe_main() {
    let v = match newest_vulkan() {
        Ok(v) => Some(v),
        Err(()) if cfg!(windows) && load_loader().is_none() => Some(0),
        Err(()) => None,
    };
    if let Some(v) = v {
        println!("vulkan {} {}", (v >> 22) & 0x7f, (v >> 12) & 0x3ff);
    }
}

/// Whether the probe's output says no card has Vulkan 1.3. Silent output (the probe crashed or could not ask) says nothing.
fn lacks_vulkan_13(out: &str) -> bool {
    let found = out.lines().find_map(|l| {
        let mut t = l.strip_prefix("vulkan ")?.split_whitespace();
        Some((t.next()?.parse::<u32>().ok()?, t.next()?.parse::<u32>().ok()?))
    });
    found.is_some_and(|v| v < (1, 3))
}

/// Runs a small program and returns what it printed; None when it fails to start or takes more than `limit`.
fn output_within(mut c: Command, limit: Duration) -> Option<String> {
    crate::setup::quiet(&mut c);
    let mut child = c.stdin(Stdio::null()).stdout(Stdio::piped()).stderr(Stdio::null()).spawn().ok()?;
    let end = Instant::now() + limit;
    // the output is a few lines, well within the pipe's buffer, so it can be read after the exit
    while child.try_wait().ok()?.is_none() {
        if Instant::now() > end {
            let _ = child.kill();
            let _ = child.wait();
            return None;
        }
        std::thread::sleep(Duration::from_millis(50));
    }
    let mut out = String::new();
    std::io::Read::read_to_string(&mut child.stdout.take()?, &mut out).ok()?;
    Some(out)
}

fn no_vulkan_13() -> bool {
    if cfg!(test) {
        return false; // current_exe is the test runner
    }
    let Ok(exe) = std::env::current_exe() else { return false };
    let mut c = Command::new(exe);
    // the check needs no layers, and an overlay's broken layer must not decide it
    c.arg(PROBE_ARG).env("VK_LOADER_LAYERS_DISABLE", "~implicit~");
    output_within(c, Duration::from_secs(20)).is_some_and(|o| lacks_vulkan_13(&o))
}

// ---- Windows settings and files ------------------------------------------------------------------------------------------------

/// `reg query`'s line for VerifiedAndReputablePolicyState says Smart App Control blocks programs: 1 is on; 0 off; 2 evaluation,
/// which blocks nothing.
fn smart_app_control_on(reg_output: &str) -> bool {
    reg_output.lines().any(|l| {
        let mut t = l.split_whitespace();
        t.next() == Some("VerifiedAndReputablePolicyState") && t.next() == Some("REG_DWORD") && t.next() == Some("0x1")
    })
}

fn smart_app_control() -> bool {
    if !cfg!(windows) {
        return false;
    }
    let mut c = Command::new("reg.exe");
    c.args(["query", r"HKLM\SYSTEM\CurrentControlSet\Control\CI\Policy", "/v", "VerifiedAndReputablePolicyState"]);
    output_within(c, Duration::from_secs(10)).is_some_and(|o| smart_app_control_on(&o))
}

/// The files of the Microsoft Visual C++ runtime that spirv-cross, glslang and Trinity Core load.
const VC_RUNTIME: [&str; 3] = ["msvcp140.dll", "vcruntime140.dll", "vcruntime140_1.dll"];

fn all_present(dirs: &[&Path]) -> bool {
    VC_RUNTIME.iter().all(|f| dirs.iter().any(|d| d.join(f).is_file()))
}

/// Windows without the runtime, in System32 and beside the shader tools (`tools_bin`).
pub fn vc_runtime_missing(tools_bin: &Path) -> bool {
    if !cfg!(windows) {
        return false;
    }
    let root = std::env::var_os("SystemRoot").unwrap_or_else(|| r"C:\Windows".into());
    let system = Path::new(&root).join("System32");
    !all_present(&[&system, tools_bin])
}

/// The warnings to show before the build, in the order to show them.
pub fn warnings(tools_bin: &Path) -> Vec<&'static str> {
    let mut out = Vec::new();
    if no_vulkan_13() {
        out.push(WARN_NO_VULKAN);
    }
    if smart_app_control() {
        out.push(WARN_SMART_APP_CONTROL);
    }
    if vc_runtime_missing(tools_bin) {
        out.push(WARN_VC_RUNTIME);
    }
    out
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn vulkan_probe_output() {
        assert!(lacks_vulkan_13("vulkan 1 2\n"));
        assert!(lacks_vulkan_13("vulkan 0 0"));
        assert!(!lacks_vulkan_13("vulkan 1 3\n"));
        assert!(!lacks_vulkan_13("vulkan 1 4\n"));
        assert!(!lacks_vulkan_13("")); // the probe crashed or could not ask
        assert!(!lacks_vulkan_13("some driver's noise\n"));
    }

    #[test]
    fn smart_app_control_states() {
        let line = |v: &str| format!("\r\nHKEY_LOCAL_MACHINE\\...\\Policy\r\n    VerifiedAndReputablePolicyState    REG_DWORD    {v}\r\n\r\n");
        assert!(smart_app_control_on(&line("0x1")));
        assert!(!smart_app_control_on(&line("0x0")));
        assert!(!smart_app_control_on(&line("0x2")));
        assert!(!smart_app_control_on(""));
    }

    #[test]
    fn runtime_files_in_either_folder() {
        let d = std::env::temp_dir().join(format!("oc-vcrt-{}", std::process::id()));
        let (a, b) = (d.join("a"), d.join("b"));
        let _ = std::fs::remove_dir_all(&d);
        std::fs::create_dir_all(&a).unwrap();
        std::fs::create_dir_all(&b).unwrap();
        std::fs::write(a.join("msvcp140.dll"), b"x").unwrap();
        std::fs::write(a.join("vcruntime140.dll"), b"x").unwrap();
        assert!(!all_present(&[&a, &b]));
        std::fs::write(b.join("vcruntime140_1.dll"), b"x").unwrap();
        assert!(all_present(&[&a, &b]));
        let _ = std::fs::remove_dir_all(&d);
    }

    #[test]
    fn keep_awake_starts_and_ends() {
        drop(KeepAwake::new());
    }
}
