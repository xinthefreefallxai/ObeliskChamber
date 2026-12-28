// SPDX-License-Identifier: GPL-3.0-or-later
//! First-run setup from a source checkout. The repository ships no game code: every step runs one of the repository's own scripts
//! on the player's PC, against the player's own dump, and writes only inside the checkout (`game/`, `work/`, build folders) and the
//! run folder. The dump itself is only read.
//!
//! Steps, in order (each is skipped when its output is already there and current, so Set up after a pause continues):
//!   python   tools/.venv with recomp/requirements.txt (uv)
//!   exefs    game/dump/exefs: the dump's NSOs, `main` written uncompressed (tools/nso/prepare_exefs.py)
//!   lift     work/build/fefw/fefw_*.lib: lift and compile the six modules (recomp/scripts/build_game.cmd fefw), main with main.sites
//!            plus the installed mods' exefs/*.sites (lift_sites_file); not done while a mod has a usable site the build lacks
//!   textures tools/textures/third_party: astc-encoder and bc7enc sources for the ASTC to BC7 transcoder (fetch_third_party.ps1)
//!   exe      game-build/fefw/build/release/ObeliskChamber.exe (game-build/scripts/build_fefw.ps1)
//!   harness  the shader translator (tools/shaders: our translator, derived from Ryujinx's; dotnet build)
//!   shaders  work/shaders/spirv: shaders found in the romfs and main, translated to SPIR-V
//!   ini      ObeliskChamber.ini in the run folder (settings.rs)
//! Pause kills the running step's process tree; the build tools keep finished work (ninja, the harness's results.tsv).

use serde::Serialize;
use std::collections::VecDeque;
use std::fs;
use std::io::{BufRead, BufReader, Read};
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::sync::atomic::{AtomicBool, AtomicU32, Ordering};
use std::sync::{Arc, Mutex};
use std::time::Duration;

pub const STEPS: [(&str, &str); 8] = [
    ("python", "Python environment"),
    ("exefs", "Game code from your dump"),
    ("lift", "Recompile the game code"),
    ("textures", "Texture transcoder sources"),
    ("exe", "Build ObeliskChamber.exe"),
    ("harness", "Shader translator"),
    ("shaders", "Translate the shaders"),
    ("ini", "Write ObeliskChamber.ini"),
];

/// The steps of the release package (no toolchain on the player's PC: the bundled Python and Zig build ObeliskChamber.exe).
pub const PACKAGE_STEPS: [(&str, &str); 3] = [
    ("build", "Recompile the game code from your dump"),
    ("shaders", "Translate the shaders"),
    ("ini", "Write ObeliskChamber.ini"),
];

/// The game's program ID (as Set up's fefw_build.py PROGRAM_ID): a mods/ folder named after another title's ID is skipped.
pub const PROGRAM_ID: u64 = 0x04007EF01F8AE000;

/// Whether `id` is the data id of one of the game's add-on contents (program ID + 0x1000 + index 1..0xFFF): mods in a folder named by
/// it are laid over that DLC's files, as on Eden (runtime common.cpp mods_list).
pub fn is_dlc_id(id: u64) -> bool {
    id & !0xFFF == PROGRAM_ID + 0x1000 && id & 0xFFF != 0
}

/// Every path the setup and Play use, derived from the checkout (or the release package), the dump and the run folder.
#[derive(Clone)]
pub struct Paths {
    /// the checkout; in the release package, the install folder
    pub repo: PathBuf,
    pub exefs: PathBuf,
    /// a patch dump's base exefs (dump.rs): sdk, subsdk0-2 and rtld come from there; None for a complete dump
    pub base_exefs: Option<PathBuf>,
    /// the romfs: a patch dump's base romfs, with `romfs_patch` (the update's changed and added files) laid over it ([fs] romfs_patch)
    pub romfs: PathBuf,
    pub romfs_patch: Option<PathBuf>,
    /// main's build ID of the dump (upper-case hex); empty when unknown
    pub build: String,
    /// the dump's dlc/ folder (add-on content the player dumped), when it holds any
    pub dlc: Option<PathBuf>,
    pub game_dir: PathBuf,
    /// the release package's tools/ folder (tools/build/fefw_build.py next to the launcher); None in a checkout
    pub package: Option<PathBuf>,
    /// The lighting shader edit (on for every player since its A/B; it was a Set up box): after the shaders are translated,
    /// tools/shaders/lighting_edit.py makes an edited copy of the lighting shader that the runtime uses ([nvn] edited_shaders)
    pub lighting_edit: bool,
}

impl Paths {
    pub fn in_game(&self, rel: &[&str]) -> PathBuf {
        rel.iter().fold(self.game_dir.clone(), |p, r| p.join(r))
    }
    pub fn python(&self) -> PathBuf {
        match &self.package {
            Some(t) => package_python(t),
            None => self.repo.join("tools").join(".venv").join("Scripts").join("python.exe"),
        }
    }
    pub fn plain_exefs(&self) -> PathBuf {
        match &self.package {
            Some(_) => self.in_game(&["exefs"]),
            None => self.repo.join("game").join("dump").join("exefs"),
        }
    }
    /// RomFS mods ([fs] mods): <run folder>/mods/<name>/romfs for the newest update, mods-131072 for 131072 (layout.rs; Set up reads
    /// the same folder: fefw_build.py mods_dir)
    pub fn mods(&self) -> PathBuf {
        crate::layout::with_suffix(&self.in_game(&["mods"]), crate::layout::suffix_of(&self.build))
    }
    pub fn libs(&self) -> PathBuf {
        self.repo.join("work").join("build").join("fefw")
    }
    pub fn exe(&self) -> PathBuf {
        match &self.package {
            Some(_) => self.in_game(&["ObeliskChamber.exe"]),
            None => exe_path(&self.repo),
        }
    }
    pub fn harness(&self) -> PathBuf {
        match &self.package {
            Some(t) => t.join("spirv_harness").join(if cfg!(windows) { "spirv_harness.exe" } else { "spirv_harness" }),
            None => self.repo.join("tools").join("shaders").join("build").join("bin").join("Release").join("net10.0").join("spirv_harness.dll"),
        }
    }
    pub fn extractor(&self) -> PathBuf {
        match &self.package {
            Some(t) => t.join("shaders").join("extract_corpus.py"),
            None => self.repo.join("tools").join("shaders").join("ampere").join("extract_corpus.py"),
        }
    }
    /// tools/shaders/lighting_edit.py (the package has it next to the extractor, with spirv-cross and glslang in shaders/bin)
    pub fn lighting_tool(&self) -> PathBuf {
        match &self.package {
            Some(t) => t.join("shaders").join("lighting_edit.py"),
            None => self.repo.join("tools").join("shaders").join("lighting_edit.py"),
        }
    }
    /// The edited modules, beside the translated ones: the runtime reads <shader cache>/../edited
    pub fn edited(&self) -> PathBuf {
        let spirv = self.spirv();
        spirv.parent().map(|d| d.join("edited")).unwrap_or_else(|| spirv.join("edited"))
    }
    pub fn corpus(&self) -> PathBuf {
        match &self.package {
            Some(_) => self.in_game(&["shader_cache", "corpus"]),
            None => self.repo.join("work").join("shaders").join("corpus"),
        }
    }
    pub fn spirv(&self) -> PathBuf {
        match &self.package {
            Some(_) => self.in_game(&["shader_cache", "spirv"]),
            None => self.repo.join("work").join("shaders").join("spirv"),
        }
    }
    pub fn bc7(&self) -> PathBuf {
        match &self.package {
            Some(_) => self.in_game(&["shader_cache", "bc7"]),
            None => self.repo.join("work").join("bc7_cache"),
        }
    }
    fn shader_stamp(&self) -> PathBuf {
        match &self.package {
            Some(_) => self.in_game(&["shader_cache", "setup.json"]),
            None => self.repo.join("work").join("shaders").join("setup.json"),
        }
    }
    pub fn log(&self) -> PathBuf {
        match &self.package {
            Some(_) => self.in_game(&["setup.log"]),
            None => self.repo.join("work").join("setup.log"),
        }
    }
}

// ---- hook sites of mods (mods/<name>/exefs/*.sites; game-build/release/fefw_build.py collect_mod_sites) ------------------------------
// A code mod can hook only an instruction main was lifted with as a site; a mod that needs its own lists them in exefs/*.sites. The
// release package's build stamp covers them (fefw_build.py --check). In a checkout, Set up lifts main with main.sites plus these
// sites (FEFW_SITES, recomp/games/fefw/CMakeLists.txt), and the lift step is not done while a mod has a site the build lacks.

const MOD_SITE_KINDS: [&str; 3] = ["inline", "midhook", "entryhook"];

/// A site list: its @nsobid (upper case, "" when it has none) and its (kind, address) lines.
fn read_site_list(path: &Path) -> Option<(String, Vec<(String, u64)>)> {
    let text = fs::read_to_string(path).ok()?;
    let mut bid = String::new();
    let mut sites = Vec::new();
    for line in text.lines() {
        let line = line.split('#').next().unwrap_or("");
        let mut t = line.split_whitespace();
        let (Some(kind), Some(arg)) = (t.next(), t.next()) else { continue };
        if kind.eq_ignore_ascii_case("@nsobid") {
            bid = arg.to_ascii_uppercase();
        } else if let Ok(a) = u64::from_str_radix(arg.trim_start_matches("0x").trim_start_matches("0X"), 16) {
            sites.push((kind.to_string(), a));
        }
    }
    Some((bid, sites))
}

/// A mod's build ID against main's: a prefix of it, the rest zeros (as fefw_build.py bid_matches and the runtime's same_build).
fn same_build(mod_bid: &str, main_bid: &str) -> bool {
    if main_bid.is_empty() {
        return true;
    }
    let mut full = main_bid.to_ascii_uppercase();
    while full.len() < 64 {
        full.push('0');
    }
    let t = mod_bid.to_ascii_uppercase();
    t.len() >= 16 && t.len() <= 64 && full.starts_with(&t) && full[t.len()..].chars().all(|c| c == '0')
}

/// main's build ID (NSO header +0x40, 32 bytes) as hex and its code (.text memory offset and size, header +0x14 / +0x18); None
/// when the file cannot be read.
fn main_header(p: &Paths) -> Option<(String, u64, u64)> {
    header_of(&p.plain_exefs().join("main"))
}

fn header_of(main: &Path) -> Option<(String, u64, u64)> {
    let mut head = [0u8; 0x60];
    fs::File::open(main).and_then(|mut f| f.read_exact(&mut head)).ok()?;
    let word = |o: usize| u32::from_le_bytes([head[o], head[o + 1], head[o + 2], head[o + 3]]) as u64;
    Some((head[0x40..0x60].iter().map(|b| format!("{b:02X}")).collect(), word(0x14), word(0x18)))
}

/// One site a mod adds: `<mod>/exefs/<file>:<line>`, kind, guest address.
type ModSite = (String, String, u64);

const MAIN_BASE: u64 = 0x71_0000_0000;
const NEXT_MODULE: u64 = 0x75_0000_0000;

/// The mods whose hook sites are left out, and why: (mod folder, reason).
type LeftOut = Vec<(String, String)>;

/// The installed mods' sites for this game build, by the rule and with the messages of game-build/release/fefw_build.py
/// collect_mod_sites (change both together): a mod with a .sites file for this main that cannot be used (a line that is not `<kind>
/// <hex address>`, a file without @nsobid or that cannot be read, an address that is not an instruction in main's code) adds none of
/// its sites and is named in the second list, so it never stops Set up. A kind a mod cannot add is skipped. A mod's exefs/ folder
/// counts whether or not the mod is switched off (so switching it needs no Set up).
fn mod_sites(p: &Paths) -> (Vec<ModSite>, LeftOut) {
    sites_below(&p.mods(), main_header(p).as_ref())
}

fn sites_below(mods: &Path, header: Option<&(String, u64, u64)>) -> (Vec<ModSite>, LeftOut) {
    let mut out = Vec::new();
    let mut left = Vec::new();
    for (name, dir) in crate::mods::code_mod_dirs(mods) {
        match one_mods_sites(&name, &dir.join("exefs"), header) {
            Ok(mut s) => out.append(&mut s),
            Err(why) => left.push((name, why)),
        }
    }
    (out, left)
}

/// The sites of the mod `name`, or why they cannot be used.
fn one_mods_sites(name: &str, exefs: &Path, header: Option<&(String, u64, u64)>) -> Result<Vec<ModSite>, String> {
    let bid = header.map(|h| h.0.as_str()).unwrap_or_default();
    let unreadable = |e: std::io::Error| format!("cannot read {name}/exefs: {e}");
    let mut files: Vec<PathBuf> = fs::read_dir(exefs)
        .map_err(unreadable)?
        .flatten()
        .map(|e| e.path())
        .filter(|f| f.is_file() && f.file_name().is_some_and(|n| n.to_string_lossy().to_lowercase().ends_with(".sites")))
        .collect();
    files.sort_by_key(|f| f.file_name().map(|n| n.to_string_lossy().to_lowercase()));
    let mut out = Vec::new();
    for f in files {
        let file = f.file_name().map(|n| n.to_string_lossy().into_owned()).unwrap_or_default();
        let where_ = format!("{name}/exefs/{file}");
        let text = fs::read(&f).map_err(unreadable)?;
        // a comment in another encoding is no problem; line ends as Python reads them
        let text = String::from_utf8_lossy(&text).replace("\r\n", "\n").replace('\r', "\n");
        let mut mbid: Option<String> = None;
        let mut recs = Vec::new();
        // the first bad line: it counts only once the build ID says the file is for this main
        let (mut problem, mut no_bid) = (None, None);
        for (i, line) in text.trim_start_matches('\u{feff}').split('\n').enumerate() {
            let ln = i + 1;
            let t: Vec<&str> = line.split('#').next().unwrap_or("").split_whitespace().collect();
            if t.is_empty() {
                continue;
            }
            if t[0].eq_ignore_ascii_case("@nsobid") {
                if t.len() == 2 {
                    mbid = Some(t[1].to_string());
                } else if no_bid.is_none() {
                    no_bid = Some(format!("{where_}:{ln}: @nsobid takes one build ID"));
                }
                continue;
            }
            if !MOD_SITE_KINDS.contains(&t[0]) {
                // a kind another port defines, or a later one: skipped, as the release script does (fefw-recomp issue #165)
                continue;
            }
            let addr = (t.len() == 2)
                .then(|| t[1].strip_prefix("0x").or(t[1].strip_prefix("0X")).unwrap_or(t[1]))
                .filter(|h| (1..=16).contains(&h.len()) && h.bytes().all(|c| c.is_ascii_hexdigit())) // from_str_radix takes a sign too
                .and_then(|h| u64::from_str_radix(h, 16).ok());
            match addr {
                Some(a) => recs.push((ln, t[0].to_string(), a)),
                None if problem.is_none() => problem = Some(format!("{where_}:{ln}: expected \"<kind> <guest address in hex>\"")),
                None => {}
            }
        }
        let Some(mbid) = mbid else {
            return Err(no_bid.unwrap_or_else(|| format!("{where_} has no @nsobid line (the build ID of the main its sites are for)")));
        };
        if !same_build(&mbid, bid) {
            continue; // another version of the game
        }
        if let Some(e) = problem {
            return Err(e);
        }
        for (ln, kind, addr) in recs {
            if addr % 4 != 0 || !(MAIN_BASE..NEXT_MODULE).contains(&addr) {
                return Err(format!("{where_}:{ln}: 0x{addr:x} is not an instruction address in main (main is at 0x{MAIN_BASE:x})"));
            }
            if let Some((_, text_off, text_size)) = header {
                if !(*text_off..text_off + text_size).contains(&(addr - MAIN_BASE)) {
                    return Err(format!("{where_}:{ln}: 0x{addr:x} is outside main's code"));
                }
            }
            out.push((format!("{where_}:{ln}"), kind, addr));
        }
    }
    Ok(out)
}

/// For the Mods page: the mods in `mods` whose hooks Set up leaves out, judged against the main of the last Set up (<game>/exefs).
/// Empty before the first one, and in a source checkout (its lift step says it: missing_sites_detail).
pub fn hooks_left_out(game_dir: &Path, mods: &Path) -> LeftOut {
    match header_of(&game_dir.join("exefs").join("main")) {
        Some(h) => sites_below(mods, Some(&h)).1,
        None => Vec::new(),
    }
}

/// The mod folder of a site's `<mod>/exefs/<file>:<line>`.
fn site_mod(where_: &str) -> &str {
    where_.split("/exefs/").next().unwrap_or(where_)
}

/// The build of main 131072, whose sites stand in before the dump is prepared (own_sites_file).
const FIRST_BUILD: &str = "DB93B0125F4850601D61C3EDDE012F8EB2ECFE77";

/// recomp/games/fefw/builds/<build>/main.sites: the hook sites of main for the prepared dump's build (the first 20 bytes of main's build
/// ID name the folder, as in config.py BUILDS); 131072's before the dump is prepared.
fn own_sites_file(p: &Paths) -> PathBuf {
    let bid = main_header(p).map(|h| h.0[..40].to_string()).unwrap_or_else(|| FIRST_BUILD.to_string());
    p.repo.join("recomp").join("games").join("fefw").join("builds").join(bid).join("main.sites")
}

/// Mods with a hook site that the lifted module libraries lack (work/build/fefw/main.sites). Empty when
/// all mod sites are present in main.sites (a mod whose sites are left out lacks none: mod_sites).
/// When main.sites does not exist yet (before the first lift), compares against the build's own main.sites (own_sites_file).
pub fn mods_missing_lift_sites(p: &Paths) -> Vec<String> {
    let site_file = p.libs().join("main.sites");
    let base_file = own_sites_file(p);
    let check_file = if site_file.is_file() { &site_file } else { &base_file };
    let Some((_, lifted)) = read_site_list(check_file) else { return vec![] };
    let lifted: std::collections::HashSet<(String, u64)> = lifted.into_iter().collect();
    let mut names: Vec<String> = Vec::new();
    for (where_, kind, a) in mod_sites(p).0 {
        let name = site_mod(&where_).to_string();
        if !lifted.contains(&(kind, a)) && !names.contains(&name) {
            names.push(name);
        }
    }
    names
}

/// Mods with a hook site that the built ObeliskChamber.exe was not lifted with (its ObeliskChamber.sites next to it). Empty when the
/// exe or its list is not there yet (the lift / exe steps are not done then anyway).
pub fn mods_missing_sites(p: &Paths) -> Vec<String> {
    let Some((_, lifted)) = read_site_list(&p.exe().with_extension("sites")) else { return vec![] };
    let lifted: std::collections::HashSet<(String, u64)> = lifted.into_iter().collect();
    let mut names: Vec<String> = Vec::new();
    for (where_, kind, a) in mod_sites(p).0 {
        let name = site_mod(&where_).to_string();
        if !lifted.contains(&(kind, a)) && !names.contains(&name) {
            names.push(name);
        }
    }
    names
}

/// One line for each mod whose hooks are left out, worded as the release script's note.
fn left_out_notes(p: &Paths) -> Vec<String> {
    mod_sites(p).1.iter().map(|(m, why)| format!("the hooks of {m} are left out: {why}")).collect()
}

/// Checkout: the site list the lift uses, main.sites plus the mods' sites (written only when it changes, since the lift depends on
/// the file). Without mod sites it is main.sites itself.
fn lift_sites_file(p: &Paths) -> Result<PathBuf, String> {
    let own_path = own_sites_file(p);
    let extra = mod_sites(p).0;
    if extra.is_empty() {
        return Ok(own_path);
    }
    let own = fs::read_to_string(&own_path).map_err(|e| format!("cannot read {}: {e}", own_path.display()))?;
    let have: std::collections::HashSet<(String, u64)> = read_site_list(&own_path).map(|(_, s)| s).unwrap_or_default().into_iter().collect();
    let mut text = own.trim_end().to_string() + "\n\n# ---- added by mods (exefs/*.sites)\n";
    let mut seen = std::collections::HashSet::new();
    for (where_, kind, a) in extra {
        if have.contains(&(kind.clone(), a)) || !seen.insert((kind.clone(), a)) {
            continue;
        }
        text += &format!("{kind} 0x{a:x}   # {where_}\n");
    }
    let out = p.libs().join("main_with_mods.sites");
    if fs::read_to_string(&out).ok().as_deref() != Some(text.as_str()) {
        fs::create_dir_all(p.libs()).map_err(|e| e.to_string())?;
        fs::write(&out, text).map_err(|e| format!("cannot write {}: {e}", out.display()))?;
    }
    Ok(out)
}

/// The mods' exefs files (also those in folders inside exefs/, where Set up finds patches too) and mod.ini files (names, sizes,
/// times), in mod folders up to four levels below mods/ as Set up finds them
/// (packs too): part of the release package's check key, so installing, updating or removing a code mod, or changing its mod.ini
/// (exefs on / off, patch_rules: Set up reads both), while the launcher runs asks fefw_build.py --check again. With them, for the same
/// reason, build_options.json and the files of a mod swap.
fn mods_exefs_stamp(p: &Paths) -> u64 {
    use std::hash::{Hash, Hasher};
    let mut h = std::collections::hash_map::DefaultHasher::new();
    let mut files: Vec<(PathBuf, u64, Option<std::time::SystemTime>)> = Vec::new();
    let mut stack = vec![(p.mods(), 0usize)];
    while let Some((dir, depth)) = stack.pop() {
        let Ok(rd) = fs::read_dir(&dir) else { continue };
        for d in rd.flatten() {
            if !d.file_type().is_ok_and(|t| t.is_dir()) || d.file_name().to_string_lossy().starts_with('.') {
                continue;
            }
            let dp = d.path();
            if let Ok(m) = fs::metadata(dp.join("mod.ini")) {
                files.push((dp.join("mod.ini"), m.len(), m.modified().ok()));
            }
            if ["romfs", "romfslite", "romfs_ext", "exefs"].iter().any(|k| dp.join(k).is_dir()) {
                exefs_files_stamped(&dp.join("exefs"), &mut files);
            } else if depth < 3 {
                stack.push((dp, depth + 1));
            }
        }
    }
    // the build options, and what the mods' code was built into with mod swap (fefw_build.py swap_in_place)
    for f in [p.in_game(&["build_options.json"]), p.in_game(&["ObeliskChamber.swap"]), p.in_game(&["exefs", "mod_swap.txt"])] {
        if let Ok(m) = fs::metadata(&f) {
            files.push((f, m.len(), m.modified().ok()));
        }
    }
    exefs_files_stamped(&p.in_game(&["mod_swap"]), &mut files);
    files.sort();
    files.hash(&mut h);
    h.finish()
}

/// The files in a mod's exefs/ and in the folders below it, skipping folders whose name starts with "." (as Set up finds patches:
/// fefw_build.py exefs_files), with their sizes and times.
fn exefs_files_stamped(exefs: &Path, files: &mut Vec<(PathBuf, u64, Option<std::time::SystemTime>)>) {
    let mut stack = vec![(exefs.to_path_buf(), 0usize)];
    while let Some((dir, depth)) = stack.pop() {
        for f in fs::read_dir(&dir).into_iter().flatten().flatten() {
            let Ok(t) = f.file_type() else { continue };
            if t.is_dir() {
                if depth < 16 && !f.file_name().to_string_lossy().starts_with('.') {
                    stack.push((f.path(), depth + 1));
                }
            } else if let Ok(m) = f.metadata() {
                files.push((f.path(), m.len(), m.modified().ok()));
            }
        }
    }
}

/// The last `fefw_build.py --check`: (done.json mtime and size, ObeliskChamber.exe mtime, the mods' exefs files, the game's
/// ObeliskChamber.ini mtime: Set up reads `[mods] exefs_order` there) -> current. The tools do not change while the launcher runs and a
/// finished build rewrites done.json, so one Python run per finished build, mod set and ini is enough.
type CheckKey = (Option<std::time::SystemTime>, u64, Option<std::time::SystemTime>, u64, Option<std::time::SystemTime>, String);
/// (key, current, the check's reason: shown under the build step when it is not current)
static BUILD_CHECK: Mutex<Option<(CheckKey, bool, String)>> = Mutex::new(None);

/// Drops the remembered build check. An update installed from inside the launcher (update.rs) changes the tools while it runs, and
/// the key above does not see that: without this, Play would start the old ObeliskChamber.exe against the new fefw_rt.dll.
pub fn forget_build_check() {
    *BUILD_CHECK.lock().unwrap() = None;
}

fn package_build_ok(p: &Paths) -> bool {
    let Some(tools) = &p.package else { return false };
    let done = p.in_game(&["build", "done.json"]);
    let (Ok(dm), true) = (fs::metadata(&done), p.exe().is_file()) else { return false };
    let key: CheckKey =
        (dm.modified().ok(), dm.len(), mtime(&p.exe()), mods_exefs_stamp(p), mtime(&p.in_game(&["ObeliskChamber.ini"])), p.build.clone());
    if let Some((k, b, _)) = BUILD_CHECK.lock().unwrap().as_ref() {
        if *k == key {
            return *b;
        }
    }
    let mut cmd = python_cmd(&p.python());
    cmd.arg(tools.join("build").join("fefw_build.py")).arg("--check").arg("--game").arg(&p.game_dir);
    cmd.arg("--exefs").arg(&p.exefs);   // the dump's version: an ObeliskChamber.exe built for the other one is not current
    // the build for this processor (cpu.rs): an ObeliskChamber.exe built for the other one is not current, so Set up rebuilds it
    if let Some(v) = crate::cpu::build_variant() {
        cmd.args(["--cpu", v]);
    }
    quiet(&mut cmd);
    let out = cmd.stdin(Stdio::null()).stderr(Stdio::null()).output();
    let ok = out.as_ref().map(|o| o.status.success()).unwrap_or(false);
    // --check prints one JSON line {"current": ..., "reason": "..."}
    let reason = out
        .ok()
        .and_then(|o| String::from_utf8_lossy(&o.stdout).lines().rev().find_map(|l| serde_json::from_str::<serde_json::Value>(l.trim()).ok()))
        .and_then(|v| v["reason"].as_str().map(String::from))
        .unwrap_or_default();
    *BUILD_CHECK.lock().unwrap() = Some((key, ok, reason));
    ok
}

/// Why the package build is not current ("" when it is): the same first two reasons as fefw_build.py check(), else the last check's.
fn build_reason(p: &Paths) -> String {
    if !p.exe().is_file() {
        return "ObeliskChamber.exe is not built yet".into();
    }
    if !p.in_game(&["build", "done.json"]).is_file() {
        return "ObeliskChamber.exe has no finished build record".into();
    }
    BUILD_CHECK.lock().unwrap().as_ref().filter(|(_, ok, _)| !ok).map(|(_, _, r)| r.clone()).unwrap_or_default()
}

/// After a Set up that a Rebuild started (forget_build) ends without a new build record, or when the launcher starts after one was
/// closed: the old record goes back, so a working ObeliskChamber.exe is playable again (fefw_build.py links to a temporary file
/// first, so a build that stopped leaves the old exe as it was). A new record makes the old one go.
pub fn settle_rebuild(p: &Paths) {
    let done = p.in_game(&["build", "done.json"]);
    let prev = p.in_game(&["build", "done.json.prev"]);
    if !prev.is_file() {
        return;
    }
    if done.is_file() {
        let _ = fs::remove_file(&prev);
    } else if fs::rename(&prev, &done).is_ok() {
        forget_build_check();
    }
}

/// The Setup page's "Rebuild the game code": moves build/done.json aside, so the next Set up lifts and links ObeliskChamber.exe again
/// (objects in build/objcache whose inputs did not change are reused, a damaged one is compiled again: fefw_build.py). For a
/// game file removed by an antivirus or damaged, and for a player who wants a fresh build. Release package only.
pub fn forget_build(p: &Paths) -> Result<(), String> {
    if p.package.is_none() {
        return Err("Rebuild is for the release package. In a checkout, delete the build folder or run the build again.".into());
    }
    let done = p.in_game(&["build", "done.json"]);
    if done.is_file() {
        let prev = p.in_game(&["build", "done.json.prev"]);
        fs::rename(&done, &prev).map_err(|e| format!("cannot move {} aside: {e}", done.display()))?;
    }
    forget_build_check();
    Ok(())
}

/// The release package's Python: tools/python/python.exe (the embeddable package) on Windows. On Linux tools/python/bin/python3
/// (a relocatable build) when the package has one, else the system's python3, which then needs the lifter's packages (zbic, lz4,
/// capstone, zstandard) installed.
pub(crate) fn package_python(tools: &Path) -> PathBuf {
    if cfg!(windows) {
        return tools.join("python").join("python.exe");
    }
    let bundled = tools.join("python").join("bin").join("python3");
    if bundled.is_file() {
        return bundled;
    }
    which("python3").unwrap_or(bundled)
}

/// A command for one of our Python scripts. -I keeps the player's own Python settings and packages out, PYTHONUTF8 included, so UTF-8
/// mode is asked for here: without it Python writes to the launcher in the Windows code page, and a mod or folder name it lacks (a
/// Japanese one on an English PC) stops the script.
pub(crate) fn python_cmd(python: &Path) -> Command {
    let mut c = Command::new(python);
    c.args(["-I", "-X", "utf8"]);
    c
}

pub fn exe_path(repo: &Path) -> PathBuf {
    repo.join("game-build").join("fefw").join("build").join("release").join("ObeliskChamber.exe")
}

pub const MODULES: [&str; 6] = ["main", "sdk", "subsdk0", "subsdk1", "subsdk2", "rtld"];

#[derive(Serialize, Clone, Default)]
pub struct StepState {
    pub id: String,
    pub title: String,
    /// "done", "todo", "running", "error"
    pub state: String,
    pub detail: String,
}

#[derive(Serialize, Clone, Default)]
pub struct Progress {
    /// "idle", "running", "done", "cancelled", "error"
    pub state: String,
    pub step: String,
    pub done: u64,
    pub total: u64,
    pub message: String,
    /// what the player should know about this run (preflight.rs, the dump check, the compile): shown while it runs and after
    pub warnings: Vec<String>,
}

/// The running job's state, shared with the page.
#[derive(Default)]
pub struct Shared {
    pub progress: Mutex<Progress>,
    pub log: Mutex<VecDeque<String>>,
    pub cancel: AtomicBool,
    pub pid: AtomicU32,
    /// the running (or last) Set up's warnings
    pub warnings: Mutex<Vec<String>>,
}

const LOG_LINES: usize = 600;

fn mtime(p: &Path) -> Option<std::time::SystemTime> {
    fs::metadata(p).ok().and_then(|m| m.modified().ok())
}

/// When Set up last finished: the newer of `exe` (ObeliskChamber.exe) and its record, since a mod swap leaves the exe as it was.
pub fn built_at(game_dir: &Path, exe: &Path) -> Option<std::time::SystemTime> {
    mtime(exe).max(mtime(&game_dir.join("build").join("done.json")))
}

/// NSO flags (0x0C) of a file, None when it is not a readable NSO.
fn nso_flags(p: &Path) -> Option<u32> {
    let mut h = [0u8; 16];
    fs::File::open(p).ok()?.read_exact(&mut h).ok()?;
    (&h[..4] == b"NSO0").then(|| u32::from_le_bytes([h[12], h[13], h[14], h[15]]))
}

fn python_ok(p: &Paths) -> bool {
    if !p.python().is_file() {
        return false;
    }
    let mut cmd = python_cmd(&p.python());
    cmd.args(["-c", "import zbic, lz4, capstone, unicorn, elftools, zstandard"]);
    quiet(&mut cmd);
    cmd.stdout(Stdio::null()).stderr(Stdio::null()).status().map(|s| s.success()).unwrap_or(false)
}

fn exefs_ok(p: &Paths) -> bool {
    let dir = p.plain_exefs();
    let stamp = fs::read_to_string(dir.join("source.txt")).unwrap_or_default();
    MODULES.iter().all(|m| dir.join(m).is_file())
        && nso_flags(&dir.join("main")).map_or(false, |f| f & 0x87 == 0)
        && stamp.lines().next().map(|l| l.trim()) == Some(crate::dump::fwd(&p.exefs).as_str())
}

fn libs_ok(p: &Paths) -> bool {
    let Some((id, _, _)) = main_header(p) else { return false };
    let libs = p.libs();
    let ready = libs.join("main.hooks.ready");
    let own = own_sites_file(p);
    let list = libs.join("main.sites");
    // The lift copies main.sites and selects the build at configure time. Neither means
    // the archive was replaced. Only the last step of building main writes this marker.
    if !libs.join("main.hooks.cpp").is_file() {
        return false;
    }
    for path in [libs.join("main.build"), ready.clone(), libs.join("modules.ready")] {
        if fs::read_to_string(path).ok().as_deref().map(str::trim) != Some(&id[..40]) {
            return false;
        }
    }
    let Some((_, required)) = read_site_list(&own) else { return false };
    let Some((_, lifted)) = read_site_list(&list) else { return false };
    let have: std::collections::HashSet<_> = lifted.into_iter().collect();
    if !required.iter().all(|site| have.contains(site)) {
        return false;
    }
    let stamp = mtime(&ready);
    for input in [list, libs.join("main.hooks.cpp"), libs.join("fefw_main.lib"), own.with_file_name("hot.txt"),
                  own.with_file_name("inline.txt"), own, p.repo.join("game-build/scripts/check_renderer_hooks.py")] {
        if mtime(&input) > stamp {
            return false;
        }
    }
    let main = mtime(&p.plain_exefs().join("main"));
    MODULES.iter().all(|m| {
        let lib = p.libs().join(format!("fefw_{m}.lib"));
        lib.is_file() && mtime(&lib) >= main
    })
}

fn exe_ok(p: &Paths) -> bool {
    let exe = mtime(&p.exe());
    exe.is_some()
        && MODULES.iter().all(|m| mtime(&p.libs().join(format!("fefw_{m}.lib"))) <= exe)
        && mods_missing_sites(p).is_empty()
}

fn textures_ok(p: &Paths) -> bool {
    p.repo.join("tools").join("textures").join("third_party").join("astc-encoder").join("Source").join("astcenc.h").is_file()
}

const SHADER_TRANSLATOR_VERSION: u32 = 6; // 6: exactness fixes from the Dec 21 review (.RZ/.RM/.RP rounding on float math and conversions, F2I.U64 NaN gives 0, IsNan of a constant folds, the f16 pack/unpack fold keeps the half rounding); 5: our own translator replaces the vendored Ryujinx one (output byte-identical to 4; translated again so every cache is ours); 4: integer abs without SAbs, which hangs NVIDIA GPUs (#121); 3: real derivatives for the NVN2 shuffle pattern (#29 eyes); 2: portable 32-lane warps (game-build/release/fefw_build.py has the same number)

/// U1 (opt-in, for Intel testers): `[setup] intel_shaders = true` in ObeliskChamber.ini translates the shaders as Ryujinx does for
/// Intel GPUs: 64-bit float math lowered to 32-bit and no barriers in divergent branches (upstream #45, for issue #81). Changing it
/// makes the next Set up translate every shader again (the stamp records it).
fn intel_shaders(p: &Paths) -> bool {
    let ini = crate::ini::Ini::parse(&fs::read_to_string(crate::settings::game_ini(&p.game_dir)).unwrap_or_default());
    matches!(ini.get("setup", "intel_shaders").map(|v| v.trim().to_ascii_lowercase()).as_deref(), Some("true" | "1" | "on" | "yes"))
}

// Each update's shaders: shader_cache/setup.json says which dump the translated shaders (spirv/, results.tsv) are from, and keeps a
// record per main build under "versions", with that version's results.tsv as spirv/results-<build>.tsv. The .spv files are named by
// their code's hash and the translator never deletes one another dump needs (only all of them, when it starts over), so a switch back
// to a version translated before with this translator only puts its results.tsv back (use_version_shaders): no extraction, no
// translation. A version's record counts only while spirv/journal.tsv starts with the line it was made under: the harness starts
// over (deletes every .spv) exactly when that line changes (another translator build or other options; tools/shaders/harness/Batch.cs).

fn shader_key(p: &Paths) -> String {
    if p.build.is_empty() { "unknown".into() } else { p.build[..p.build.len().min(40)].to_ascii_uppercase() }
}

/// The first line of the harness's journal (its translator build and options), "" without one.
fn journal_head(p: &Paths) -> String {
    // the first line only: the journal grows with every shader translated
    let Ok(f) = fs::File::open(p.spirv().join("journal.tsv")) else { return String::new() };
    let mut line = String::new();
    if BufReader::new(f).read_line(&mut line).is_err() {
        return String::new();
    }
    line.trim_end_matches(['\n', '\r']).to_string()
}

fn read_shader_stamp(p: &Paths) -> serde_json::Value {
    serde_json::from_str(&fs::read_to_string(p.shader_stamp()).unwrap_or_default()).unwrap_or_default()
}

/// Writes shader_cache/setup.json, making its folder first: on a new install shader_cache does not exist yet when translate_shaders
/// marks the shaders unfinished (the extractor makes it later), and the write would fail Set up with "os error 3".
fn write_shader_stamp(p: &Paths, v: &serde_json::Value) -> Result<(), String> {
    crate::settings::write_atomic(&p.shader_stamp(), &v.to_string())
}

/// The record of translated shaders for this dump (also the stamp's top level).
fn shader_record(p: &Paths, crashed: usize) -> serde_json::Value {
    serde_json::json!({ "complete": true, "translator_version": SHADER_TRANSLATOR_VERSION, "romfs": crate::dump::fwd(&p.romfs),
                        "romfs_patch": p.romfs_patch.as_deref().map(crate::dump::fwd), "crashed": crashed, "intel_shaders": intel_shaders(p),
                        "journal": journal_head(p) })
}

/// A record made from this dump with this translator. `same_journal`: also under the journal that is there now (a version's record
/// that is not the active one: the translator may have started over since).
fn record_ok(v: &serde_json::Value, p: &Paths, same_journal: bool) -> bool {
    v["complete"].as_bool() == Some(true)
        && v["translator_version"].as_u64() == Some(SHADER_TRANSLATOR_VERSION as u64)
        && v["romfs"].as_str() == Some(crate::dump::fwd(&p.romfs).as_str())
        && v["romfs_patch"].as_str() == p.romfs_patch.as_deref().map(crate::dump::fwd).as_deref()
        && v["intel_shaders"].as_bool().unwrap_or(false) == intel_shaders(p)
        && (!same_journal || v["journal"].as_str().is_some_and(|j| !j.is_empty() && j == journal_head(p)))
}

fn version_results(p: &Paths) -> PathBuf {
    p.spirv().join(format!("results-{}.tsv", shader_key(p)))
}

/// A valid list can have no .spv files (all shaders crashed or were unsupported). It must still have results.
/// Check the columns used below, allowing the translator to add more columns at the end.
fn shader_results(path: &Path) -> Option<String> {
    let text = fs::read_to_string(path).ok()?;
    let mut rows = text.lines().filter(|line| !line.trim().is_empty()).peekable();
    if !rows.next()?.split('\t').take(5).eq(["hash", "group", "stage", "stages_using", "status"]) {
        return None;
    }
    rows.peek()?;
    for row in rows {
        let mut fields = row.split('\t');
        if fields.next()?.is_empty() || fields.nth(3)?.is_empty() {
            return None;
        }
    }
    Some(text)
}

/// How many shaders the translator kept (tools/shaders/harness/Batch.cs KeepsSpv) whose .spv is missing or empty.
/// A missing or broken list means the translation itself is incomplete.
fn missing_spv(spirv: &Path, results: &Path) -> Option<usize> {
    let text = shader_results(results)?;
    let mut want: std::collections::HashSet<String> = text
        .lines()
        .skip(1)
        .filter_map(|l| {
            let mut f = l.split('\t');
            let hash = f.next()?;
            matches!(f.nth(3)?, "ok" | "ok-retry" | "invalid").then(|| format!("{hash}.spv"))
        })
        .collect();
    // one listing of the folder rather than a lookup per shader (about 12,000 of them)
    if let Ok(dir) = fs::read_dir(spirv) {
        for e in dir.flatten() {
            let Ok(name) = e.file_name().into_string() else { continue };
            if want.contains(&name) && e.metadata().is_ok_and(|m| m.is_file() && m.len() > 0) {
                want.remove(&name);
            }
        }
    }
    Some(want.len())
}

/// The translated shaders are this dump's: the active ones (the stamp's top level, from this main build or from a stamp of a release
/// before the per-version records), or this version's record with its results.tsv kept (use_version_shaders puts it back).
fn shaders_ok(p: &Paths) -> bool {
    shaders_missing(p) == Some(0)
}

/// None: not translated for this dump. Some(n): translated, and n of the .spv files are gone or empty since.
fn shaders_missing(p: &Paths) -> Option<usize> {
    let v = read_shader_stamp(p);
    let key = shader_key(p);
    let active = v["build"].as_str().map_or(true, |b| b == key);
    let live = p.spirv().join("results.tsv");
    if !live.is_file() {
        return None;
    }
    // the list this version's shaders are checked against: results.tsv itself, or the copy use_version_shaders puts back
    let results = if active && record_ok(&v, p, false) {
        live
    } else if record_ok(&v["versions"][&key], p, true) && version_results(p).is_file() {
        version_results(p)
    } else {
        return None;
    };
    missing_spv(&p.spirv(), &results)
}

/// A switch back to a version translated before: its results.tsv goes back in place (copied only when it differs, so the lighting
/// edit's stamp stays) and its record becomes the active one.
fn use_version_shaders(r: &Runner, p: &Paths) -> Result<(), String> {
    let mut v = read_shader_stamp(p);
    let key = shader_key(p);
    // the active shaders are this version's already (a stamp from before the per-version records has no build); a stamp left by a
    // translation that stopped (complete false) is not, whatever results.tsv holds
    let active = v["build"].as_str().map_or(true, |b| b == key) && record_ok(&v, p, false);
    if active || !record_ok(&v["versions"][&key], p, true) {
        return Ok(());
    }
    let saved = version_results(p);
    let Some(want) = shader_results(&saved) else { return Ok(()) };
    let live = p.spirv().join("results.tsv");
    if fs::read(&live).ok().as_deref() != Some(want.as_bytes()) {
        // If either replacement fails, the next run must restore a saved list before trusting the active one.
        write_shader_stamp(p, &serde_json::json!({ "complete": false, "versions": &v["versions"] }))?;
        crate::settings::write_atomic(&live, &want)?;
    }
    let rec = v["versions"][&key].clone();
    let versions = v["versions"].take();
    let mut top = rec;
    top["build"] = serde_json::Value::String(key.clone());
    top["versions"] = versions;
    v = top;
    write_shader_stamp(p, &v)?;
    r.log(vec![format!("Using the shaders translated earlier for this version (main {key}): nothing to find or translate.")]);
    Ok(())
}

/// What the edited lighting shader was made from: the tool and the translated shaders. A stamp that differs (a new launcher, shaders
/// translated again) makes the next Set up run the tool again.
fn lighting_marker(p: &Paths) -> serde_json::Value {
    let mut m = serde_json::json!({ "tool": file_stamp(&p.lighting_tool()), "shaders": file_stamp(&p.spirv().join("results.tsv")) });
    // the tool's programs could not start: run it again once the runtime is installed
    if crate::preflight::vc_runtime_missing(&tools_bin(p)) {
        m["no_vc_runtime"] = true.into();
    }
    m
}

/// Whether the lighting step, as `have` records it, would do the same now. A runtime removed since a run that had it changes
/// nothing about an existing edit. An old stamp with no edit needs one run to record the missing runtime.
fn lighting_current(p: &Paths, have: &serde_json::Value, now: &serde_json::Value) -> bool {
    if have.get("no_vc_runtime").is_none() && now["no_vc_runtime"] == true {
        let mut now = now.clone();
        if let Some(o) = now.as_object_mut() {
            o.remove("no_vc_runtime");
        }
        return *have == now && edited_modules(p).iter().any(|f| f.is_file());
    }
    have == now
}

/// Where the lighting tool's programs are (spirv-cross, glslang).
fn tools_bin(p: &Paths) -> PathBuf {
    p.lighting_tool().with_file_name("bin")
}

fn lighting_stamp(p: &Paths) -> PathBuf {
    p.edited().join("setup.json")
}

/// The edit is wanted and the tool ran on these shaders, or it is not wanted and no edited module is left.
fn lighting_ok(p: &Paths) -> bool {
    if p.lighting_edit {
        let have: serde_json::Value = serde_json::from_str(&fs::read_to_string(lighting_stamp(p)).unwrap_or_default()).unwrap_or_default();
        lighting_current(p, &have, &lighting_marker(p))
    } else {
        !edited_modules(p).iter().any(|f| f.is_file())
    }
}

fn edited_modules(p: &Paths) -> Vec<PathBuf> {
    fs::read_dir(p.edited())
        .map(|d| d.filter_map(|e| e.ok()).map(|e| e.path()).filter(|f| f.extension().and_then(|x| x.to_str()) == Some("spv")).collect())
        .unwrap_or_default()
}

/// Removes the modules the lighting tool wrote last time (edit.json's "shaders"), and edit.json unless keep_report (the tool may have
/// just written why it left the shader alone). Other modules in the folder (a developer's own edited shaders) stay. Returns how many
/// modules were removed.
fn remove_tool_edits(p: &Paths, keep_report: bool) -> usize {
    let report: serde_json::Value =
        serde_json::from_str(&fs::read_to_string(p.edited().join("edit.json")).unwrap_or_default()).unwrap_or_default();
    let mut n = 0;
    if let Some(shaders) = report.get("shaders").and_then(|s| s.as_object()) {
        for h in shaders.keys() {
            if h.len() == 16 && h.bytes().all(|b| b.is_ascii_hexdigit()) && fs::remove_file(p.edited().join(format!("{h}.spv"))).is_ok() {
                n += 1;
            }
        }
    }
    if !keep_report {
        let _ = fs::remove_file(p.edited().join("edit.json"));
    }
    n
}

/// Set up's lighting shader step (made for every player). It never stops Set up: when the tool
/// cannot run or leaves the shader alone, the log says so and the game uses the translated shader.
fn lighting_step(r: &Runner, p: &Paths, cwd: &Path) -> Result<bool, String> {
    // (lighting_edit is always true from the launcher now; false is left for tests and for a caller that wants the translated shader)
    if lighting_ok(p) {
        return Ok(true);
    }
    if !p.lighting_edit {
        for f in edited_modules(p) {
            let _ = fs::remove_file(f);
        }
        let _ = fs::remove_file(lighting_stamp(p));
        let _ = fs::remove_file(p.edited().join("edit.json"));
        r.log(vec!["Lighting shader edit: not wanted, so the edited shader was removed. The game uses the translated shader.".to_string()]);
        return Ok(true);
    }
    if !p.lighting_tool().is_file() {
        // The tool removes its own earlier edits when it runs; without it, remove them here, or the runtime keeps taking an edit
        // made from an older translation (it matches edited modules by file name only).
        let removed = remove_tool_edits(p, false);
        r.log(vec![format!(
            "Lighting shader edit: {} is missing, so no edit was made{}. The game uses the translated shader.",
            crate::dump::fwd(&p.lighting_tool()),
            if removed > 0 { " and the earlier edit was removed" } else { "" }
        )]);
    } else {
        let mut c = python_cmd(&p.python());
        c.arg(p.lighting_tool()).arg("--spirv").arg(p.spirv()).arg("--out").arg(p.edited());
        match r.run("shaders", "Editing the lighting shader", c, cwd) {
            Ok(true) => {}
            Ok(false) => return Ok(false),
            Err(e) => {
                // Python missing or the tool stopped before it removed its earlier edit: remove it here (edit.json lists it)
                remove_tool_edits(p, true);
                r.log(vec![format!("Lighting shader edit: the tool did not finish ({}). The game uses the translated shader.", e.lines().next().unwrap_or(""))])
            }
        }
    }
    let _ = fs::create_dir_all(p.edited());
    fs::write(lighting_stamp(p), lighting_marker(p).to_string()).map_err(|e| e.to_string())?;
    Ok(true)
}

/// What is done already, step by step (the page's checklist).
pub fn steps(p: &Paths, running: Option<&str>) -> Vec<StepState> {
    let list: &[(&str, &str)] = if p.package.is_some() { &PACKAGE_STEPS } else { &STEPS };
    // one listing of the translated shaders for both of its steps
    let shaders = std::cell::OnceCell::new();
    let missing = || *shaders.get_or_init(|| shaders_missing(p));
    let done = |id: &str| match id {
        "build" => package_build_ok(p),
        "python" => python_ok(p),
        "exefs" => exefs_ok(p),
        "lift" => libs_ok(p) && mods_missing_lift_sites(p).is_empty(),
        "exe" => exe_ok(p),
        "textures" => textures_ok(p),
        "harness" => p.harness().is_file() && missing() == Some(0),
        "shaders" => missing() == Some(0) && lighting_ok(p),
        "ini" => crate::settings::play_paths_ok(&p.game_dir, p),
        _ => false,
    };
    list
        .iter()
        .map(|(id, title)| StepState {
            id: id.to_string(),
            title: title.to_string(),
            state: if running == Some(*id) { "running".into() } else if done(id) { "done".into() } else { "todo".into() },
            detail: if *id == "shaders" && missing().is_some_and(|n| n > 0) {
                format!("{} translated shader files are missing: Set up translates them again", missing().unwrap_or(0))
            } else if *id == "lift" && p.package.is_none() {
                missing_sites_detail(p)
            } else if *id == "build" && p.package.is_some() && !done(id) {
                build_reason(p)
            } else {
                String::new()
            },
        })
        .collect()
}

/// The lift step's note: the mods with hook sites the build lacks, and those whose hooks are left out.
fn missing_sites_detail(p: &Paths) -> String {
    let mut notes = left_out_notes(p);
    let names = mods_missing_lift_sites(p);
    if !names.is_empty() {
        notes.insert(0, format!("new hook sites from {}: Set up lifts the game with them", names.join(", ")));
    }
    notes.join("; ")
}

pub fn complete(p: &Paths) -> bool {
    steps(p, None).iter().all(|s| s.state == "done")
}

/// A program started from the AppImage gets the host's environment, not the AppImage's: its AppRun points PYTHONHOME, GTK_*,
/// GIO/GST/QT module paths and more into its temporary mount, which breaks Python programs (umu-run, Proton's script) and anything
/// that outlives the launcher (Steam started again by Add to Steam). Variables naming the mount lose those entries (and go when
/// nothing is left); the AppImage's own variables go. Nothing changes outside an AppImage.
pub(crate) fn host_env(cmd: &mut Command) {
    if !cfg!(target_os = "linux") {
        return;
    }
    let vars: Vec<(String, String)> = std::env::vars_os().filter_map(|(k, v)| Some((k.into_string().ok()?, v.into_string().ok()?))).collect();
    for (k, v) in appimage_fixes(&vars) {
        match v {
            Some(v) => cmd.env(k, v),
            None => cmd.env_remove(k),
        };
    }
}

/// What host_env changes in `vars` (an environment with an AppImage's APPDIR in it): (name, new value), None removes it.
pub(crate) fn appimage_fixes(vars: &[(String, String)]) -> Vec<(String, Option<String>)> {
    // only an AppImage's AppRun: on Windows (';' lists) or with an APPDIR some other program set, nothing is touched. RecompLauncher
    // starts an AppImage's AppRun unpacked, without APPIMAGE (it sets RECOMPLAUNCHER=1): its APPDIR is the game's folder, and the
    // AppRun's library and Python paths into it are dropped the same way
    let has = |name: &str, f: &dyn Fn(&str) -> bool| vars.iter().any(|(k, v)| k == name && f(v));
    let mounted = has("APPIMAGE", &|v| !v.is_empty());
    let unpacked = !mounted && has("RECOMPLAUNCHER", &|v| v.trim() == "1");
    if !cfg!(target_os = "linux") || !(mounted || unpacked) {
        return vec![];
    }
    let Some(appdir) = vars.iter().find(|(k, _)| k == "APPDIR").map(|(_, d)| d.trim_end_matches('/').to_string()).filter(|d| d.len() > 1) else {
        return vec![];
    };
    // unpacked, APPDIR is the game's folder, which RecompLauncher's own variables (RECOMPLAUNCHER_DATA, the setup step's TMPDIR, TEMP
    // and TMP) and the player's launch options also point into: only the AppRun's entries go, by whole path, and those stay
    let mine = |p: &str| if unpacked { p == appdir || p.starts_with(&format!("{appdir}/")) } else { p.contains(&appdir) };
    let mut out = vec![];
    for (k, v) in vars {
        if matches!(k.as_str(), "APPDIR" | "APPIMAGE" | "ARGV0" | "OWD" | "PYTHONHOME" | "PYTHONPATH" | "PYTHONDONTWRITEBYTECODE" | "PERLLIB") {
            out.push((k.clone(), None));
        } else if unpacked && (k.starts_with("RECOMPLAUNCHER") || matches!(k.as_str(), "TMPDIR" | "TEMP" | "TMP")) {
            continue;
        } else if v.split(':').any(&mine) {
            let kept: Vec<&str> = v.split(':').filter(|p| !p.is_empty() && !mine(p)).collect();
            out.push((k.clone(), (!kept.is_empty()).then(|| kept.join(":"))));
        }
    }
    out
}

pub(crate) fn quiet(cmd: &mut Command) {
    host_env(cmd);
    #[cfg(windows)]
    {
        use std::os::windows::process::CommandExt;
        // CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS (the compilers it starts inherit it)
        cmd.creation_flags(0x0800_0000 | 0x0000_4000);
    }
    #[cfg(unix)]
    {
        use std::os::unix::process::CommandExt;
        // its own process group, so kill_tree ends everything it starts (the lifter's workers, the compilers). Not under RecompLauncher
        // (`--prepare`, nothing here cancels): its Cancel ends the setup step's process group, which then takes these along
        if !std::env::var("RECOMPLAUNCHER").is_ok_and(|v| v.trim() == "1") {
            cmd.process_group(0);
        }
    }
}

/// Ends a process and everything it started (cmake, ninja, the compilers, the lifter's workers).
pub fn kill_tree(pid: u32) {
    if pid == 0 {
        return;
    }
    #[cfg(windows)]
    {
        let mut cmd = Command::new("taskkill");
        cmd.args(["/T", "/F", "/PID", &pid.to_string()]);
        quiet(&mut cmd);
        let _ = cmd.stdout(Stdio::null()).stderr(Stdio::null()).status();
    }
    #[cfg(unix)]
    {
        // quiet() made the process a group leader: a negative pid signals the whole group
        let _ = Command::new("kill").args(["-KILL", "--", &format!("-{pid}")]).stdout(Stdio::null()).stderr(Stdio::null()).status();
    }
}

/// ninja's "[12/345] ..." prefix.
fn ninja_progress(line: &str) -> Option<(u64, u64)> {
    let rest = line.strip_prefix('[')?;
    let (nums, _) = rest.split_once(']')?;
    let (a, b) = nums.split_once('/')?;
    Some((a.trim().parse().ok()?, b.trim().parse().ok()?))
}

/// "scan: 12 345" (extract_corpus.py --progress) or the harness's "done N/M" style lines.
fn tool_progress(line: &str) -> Option<(u64, u64)> {
    if let Some(rest) = line.strip_prefix("@progress ") {
        let mut it = rest.split_whitespace().skip(1);
        return Some((it.next()?.parse().ok()?, it.next()?.parse().ok()?));
    }
    if let Some(rest) = line.strip_prefix("scan: ") {
        let mut it = rest.split_whitespace();
        return Some((it.next()?.parse().ok()?, it.next()?.parse().ok()?));
    }
    ninja_progress(line)
}

pub struct Runner<'a> {
    pub shared: &'a Arc<Shared>,
    pub emit: &'a (dyn Fn(Progress) + Sync),
    pub emit_log: &'a (dyn Fn(Vec<String>) + Sync),
    pub log_file: Mutex<Option<fs::File>>,
    pub log_path: PathBuf,
}

impl Runner<'_> {
    fn log(&self, lines: Vec<String>) {
        if lines.is_empty() {
            return;
        }
        {
            let mut q = self.shared.log.lock().unwrap();
            for l in &lines {
                q.push_back(l.clone());
                while q.len() > LOG_LINES {
                    q.pop_front();
                }
            }
        }
        if let Some(f) = self.log_file.lock().unwrap().as_mut() {
            use std::io::Write;
            for l in &lines {
                let _ = writeln!(f, "{l}");
            }
        }
        (self.emit_log)(lines);
    }

    /// A warning for the player: in the log, and on the page from the next progress update on. Once per run.
    fn warn(&self, text: &str) {
        {
            let mut w = self.shared.warnings.lock().unwrap();
            if w.iter().any(|x| x == text) {
                return;
            }
            w.push(text.to_string());
        }
        self.log(vec![format!("warning: {text}")]);
    }

    fn progress(&self, step: &str, done: u64, total: u64, message: &str) {
        let warnings = self.shared.warnings.lock().unwrap().clone();
        let p = Progress { state: "running".into(), step: step.into(), done, total, message: message.into(), warnings };
        *self.shared.progress.lock().unwrap() = p.clone();
        (self.emit)(p);
    }

    /// Runs one command to the end, streaming its output into the log. Ok(true) = success, Ok(false) = paused.
    fn run(&self, step: &str, message: &str, mut cmd: Command, cwd: &Path) -> Result<bool, String> {
        if self.shared.cancel.load(Ordering::SeqCst) {
            return Ok(false);
        }
        self.progress(step, 0, 0, message);
        self.log(vec![format!("> {:?}", cmd)]);
        cmd.current_dir(cwd);
        cmd.env("PYTHONUNBUFFERED", "1").env("NINJA_STATUS", "[%f/%t] ");
        quiet(&mut cmd);
        let mut child = cmd
            .stdin(Stdio::null())
            .stdout(Stdio::piped())
            .stderr(Stdio::piped())
            .spawn()
            .map_err(|e| format!("could not start {:?}: {}", cmd.get_program(), e))?;
        self.shared.pid.store(child.id(), Ordering::SeqCst);
        let (tx, rx) = std::sync::mpsc::channel::<String>();
        let tx2 = tx.clone();
        let out = child.stdout.take().unwrap();
        let err = child.stderr.take().unwrap();
        let read = |r: Box<dyn Read + Send>, tx: std::sync::mpsc::Sender<String>| {
            std::thread::spawn(move || {
                for l in BufReader::new(r).split(b'\n').map_while(Result::ok) {
                    let s = String::from_utf8_lossy(&l).trim_end_matches('\r').to_string();
                    if tx.send(s).is_err() {
                        break;
                    }
                }
            })
        };
        let t1 = read(Box::new(out), tx);
        let t2 = read(Box::new(err), tx2);
        let mut batch = Vec::new();
        let mut script_error: Option<String> = None;
        let mut last = std::time::Instant::now();
        loop {
            if self.shared.cancel.load(Ordering::SeqCst) {
                kill_tree(child.id());
            }
            match rx.recv_timeout(Duration::from_millis(150)) {
                Ok(l) => {
                    if let Some((d, t)) = tool_progress(&l) {
                        let text = l.strip_prefix("@progress ").and_then(|r| r.splitn(4, ' ').nth(3)).unwrap_or(message).to_string();
                        self.progress(step, d, t, &text);
                    }
                    if let Some(e) = l.strip_prefix("@error ") {
                        script_error = Some(e.replace("\\n", "\n"));
                    }
                    if let Some(w) = l.strip_prefix("@warn ") {
                        self.warn(w);
                    }
                    batch.push(l);
                }
                Err(std::sync::mpsc::RecvTimeoutError::Timeout) => {}
                Err(std::sync::mpsc::RecvTimeoutError::Disconnected) => break,
            }
            if !batch.is_empty() && (last.elapsed() > Duration::from_millis(250) || batch.len() > 200) {
                self.log(std::mem::take(&mut batch));
                last = std::time::Instant::now();
            }
        }
        self.log(batch);
        let _ = t1.join();
        let _ = t2.join();
        let st = child.wait().map_err(|e| e.to_string())?;
        self.shared.pid.store(0, Ordering::SeqCst);
        if self.shared.cancel.load(Ordering::SeqCst) {
            return Ok(false);
        }
        if st.success() {
            Ok(true)
        } else if st.code() == Some(2) && script_error.is_none() && step == "build" {
            Ok(false)
        } else if let Some(e) = script_error {
            Err(e)
        } else {
            Err(format!("{} failed ({}). The last lines of the log say why; the full log is {}.", message, st, crate::dump::fwd(&self.log_path)))
        }
    }
}

fn which(exe: &str) -> Option<PathBuf> {
    let path = std::env::var_os("PATH")?;
    std::env::split_paths(&path).map(|d| d.join(exe)).find(|p| p.is_file())
}

/// A tool on PATH or in one of its usual install folders.
fn find_tool(names: &[&str], extra: &[PathBuf]) -> Option<PathBuf> {
    names.iter().find_map(|n| which(n)).or_else(|| extra.iter().find(|p| p.is_file()).cloned())
}

fn local_appdata(rel: &str) -> PathBuf {
    PathBuf::from(std::env::var("LOCALAPPDATA").unwrap_or_default()).join(rel)
}

pub fn powershell() -> PathBuf {
    find_tool(&["pwsh.exe"], &[PathBuf::from(r"C:\Program Files\PowerShell\7\pwsh.exe")]).unwrap_or_else(|| PathBuf::from("powershell.exe"))
}

/// One build prerequisite and whether it was found (the page lists them before Set up).
#[derive(Serialize, Clone)]
pub struct Tool {
    pub name: String,
    pub ok: bool,
    pub found: String,
    pub hint: String,
}

pub fn check_tools(package: bool) -> Vec<Tool> {
    if package {
        return vec![]; // everything the release package needs is in it
    }
    let pf = |rel: &str| PathBuf::from(std::env::var("ProgramFiles").unwrap_or_else(|_| r"C:\Program Files".into())).join(rel);
    let pf86 = |rel: &str| PathBuf::from(std::env::var("ProgramFiles(x86)").unwrap_or_else(|_| r"C:\Program Files (x86)".into())).join(rel);
    let llvm = std::env::var("NX_LLVM").ok().map(|d| PathBuf::from(d).join("clang-cl.exe"));
    let tc_llvm = std::env::var("NX_TOOLCHAIN").ok().map(|d| PathBuf::from(d).join("llvm").join("bin").join("clang-cl.exe"));
    let items: Vec<(&str, Option<PathBuf>, &str)> = vec![
        ("Visual Studio C++ tools", find_tool(&[], &[pf86(r"Microsoft Visual Studio\Installer\vswhere.exe")]),
         "Visual Studio 2022 Build Tools or newer with \"Desktop development with C++\"."),
        ("LLVM (clang-cl)", find_tool(&["clang-cl.exe"], &[llvm.unwrap_or_default(), tc_llvm.unwrap_or_default(), pf(r"LLVM\bin\clang-cl.exe")]),
         "LLVM 23 or newer from github.com/llvm/llvm-project/releases (or set NX_LLVM to its bin folder, or NX_TOOLCHAIN to a folder with llvm\\bin)."),
        ("CMake", find_tool(&["cmake.exe"], &[pf(r"CMake\bin\cmake.exe")]), "CMake 3.25 or newer (winget install Kitware.CMake)."),
        ("Ninja", find_tool(&["ninja.exe"], &[local_appdata(r"Microsoft\WinGet\Links\ninja.exe")]), "winget install Ninja-build.Ninja"),
        ("uv (Python)", find_tool(&["uv.exe"], &[local_appdata(r"Microsoft\WinGet\Links\uv.exe")]), "winget install astral-sh.uv"),
        (".NET SDK", find_tool(&["dotnet.exe"], &[pf(r"dotnet\dotnet.exe")]), ".NET 10 SDK (winget install Microsoft.DotNet.SDK.10)."),
        ("Git", find_tool(&["git.exe"], &[pf(r"Git\cmd\git.exe")]), "winget install Git.Git (fetches the texture transcoder's sources)."),
    ];
    items
        .into_iter()
        .map(|(name, p, hint)| {
            // a clang-cl older than 22 is listed as missing: the Visual Studio 18 C++ library (MSVC 14.52) refuses it with STL1000
            let old = name.starts_with("LLVM") && p.as_deref().and_then(clang_major).is_some_and(|v| v < 22);
            let found = p.as_ref().map(|p| crate::dump::fwd(p)).unwrap_or_default();
            Tool { name: name.into(), ok: p.is_some() && !old, found, hint: hint.into() }
        })
        .collect()
}

/// The major version clang-cl reports ("clang version 23.1.3" gives 23); None when it does not run or says something else.
fn clang_major(exe: &Path) -> Option<u32> {
    let mut cmd = Command::new(exe);
    cmd.arg("--version").stdin(Stdio::null()).stderr(Stdio::null());
    #[cfg(windows)]
    {
        use std::os::windows::process::CommandExt;
        cmd.creation_flags(0x0800_0000); // CREATE_NO_WINDOW
    }
    let out = cmd.output().ok()?;
    let text = String::from_utf8_lossy(&out.stdout);
    let rest = &text[text.find("clang version ")? + "clang version ".len()..];
    rest.split(|c: char| !c.is_ascii_digit()).next()?.parse().ok()
}

fn run_package_steps(r: &Runner, p: &Paths, tools: &Path, jobs: usize) -> Result<bool, String> {
    let game = &p.game_dir;
    fs::create_dir_all(game).map_err(|e| format!("cannot create {}: {}", game.display(), e))?;
    if !p.python().is_file() {
        return Err(format!("The bundled Python is missing ({}). Extract the release zip again so tools/ is complete.", crate::dump::fwd(&p.python())));
    }
    if !package_build_ok(p) {
        let mut c = python_cmd(&p.python());
        c.arg(tools.join("build").join("fefw_build.py")).arg("--exefs").arg(&p.exefs).arg("--game").arg(game);
        if let Some(b) = &p.base_exefs {
            c.arg("--base-exefs").arg(b);
        }
        c.args(["--jobs", &jobs.to_string()]);
        let variant = crate::cpu::build_variant();
        if let Some(v) = variant {
            c.args(["--cpu", v]);
        }
        let what = if variant == Some("compat") {
            "Recompiling the game code from your dump (the compatible build for processors without FMA3)"
        } else {
            "Recompiling the game code from your dump"
        };
        if !r.run("build", what, c, game)? {
            return Ok(false);
        }
        *BUILD_CHECK.lock().unwrap() = None;
    }
    shader_steps(r, p, jobs, game)?;
    if r.shared.cancel.load(Ordering::SeqCst) {
        return Ok(false);
    }
    r.progress("ini", 0, 0, "Writing ObeliskChamber.ini");
    crate::settings::ensure_play_paths(&p.game_dir, p)?;
    Ok(true)
}

/// Size and modification time of a file ("" when missing): enough to tell that it was replaced.
fn file_stamp(path: &Path) -> String {
    fs::metadata(path)
        .map(|m| {
            let t = m.modified().ok().and_then(|t| t.duration_since(std::time::UNIX_EPOCH).ok()).map(|d| d.as_secs()).unwrap_or(0);
            format!("{}:{}", m.len(), t)
        })
        .unwrap_or_default()
}

/// What the shader corpus was extracted from; a corpus whose marker differs is extracted again.
fn corpus_marker(p: &Paths) -> serde_json::Value {
    serde_json::json!({
        "translator_version": SHADER_TRANSLATOR_VERSION,
        "romfs": crate::dump::fwd(&p.romfs),
        "romfs_patch": p.romfs_patch.as_deref().map(crate::dump::fwd),
        "exefs": crate::dump::fwd(&p.plain_exefs()),
        "main": file_stamp(&p.plain_exefs().join("main")),
        "extractor": file_stamp(&p.extractor()),
    })
}

/// Finds the shaders in the romfs and main and translates them to SPIR-V (both modes).
fn shader_steps(r: &Runner, p: &Paths, jobs: usize, cwd: &Path) -> Result<bool, String> {
    use_version_shaders(r, p)?;
    if !shaders_ok(p) && !translate_shaders(r, p, jobs, cwd)? {
        return Ok(false);
    }
    lighting_step(r, p, cwd)
}

fn translate_shaders(r: &Runner, p: &Paths, jobs: usize, cwd: &Path) -> Result<bool, String> {
    if !p.harness().is_file() {
        return Err(format!("The shader translator is missing ({}).", crate::dump::fwd(&p.harness())));
    }
    // this version's record goes, and the active shaders count as unfinished until the translation ends; other versions' records stay
    let mut st = read_shader_stamp(p);
    let key = shader_key(p);
    let mut versions = match st["versions"].take() {
        serde_json::Value::Object(m) => m,
        _ => serde_json::Map::new(),
    };
    versions.remove(&key);
    // a record from other translator options or another translator build: the harness starts over for this run (journal.tsv header)
    // and deletes every .spv, so that version is translated again too when it is set up next (record_ok compares the journal line)
    let intel_now = intel_shaders(p);
    versions.retain(|_, r| {
        r["translator_version"].as_u64() == Some(SHADER_TRANSLATOR_VERSION as u64) && r["intel_shaders"].as_bool().unwrap_or(false) == intel_now
    });
    let _ = fs::remove_file(version_results(p));
    st = serde_json::json!({ "complete": false, "versions": versions.clone() });
    write_shader_stamp(p, &st)?;
    // The corpus is deleted once the shaders are translated, so one that is still there is from a Set up that stopped in
    // the translation. Its marker (written only after the extractor finished) says which dump and extractor made it.
    let marker = p.corpus().join("setup-corpus.json");
    let want = corpus_marker(p);
    let have: serde_json::Value = serde_json::from_str(&fs::read_to_string(&marker).unwrap_or_default()).unwrap_or_default();
    if have == want && p.corpus().join("unique.tsv").is_file() {
        r.log(vec![format!("Reusing the shaders found earlier in {}", crate::dump::fwd(&p.corpus()))]);
    } else {
        let _ = fs::remove_file(&marker);
        let mut c = python_cmd(&p.python());
        c.arg(p.extractor()).arg("--romfs").arg(&p.romfs).arg("--main").arg(p.plain_exefs().join("main"));
        if let Some(rp) = &p.romfs_patch {
            c.arg("--romfs-patch").arg(rp);   // the update's own shader files, over the base's (a patch dump: dump.rs)
        }
        c.arg("--exefs").arg(p.plain_exefs()).arg("--out").arg(p.corpus()).args(["--jobs", &jobs.min(8).to_string(), "--progress"]);
        if !r.run("shaders", "Finding the shaders in your romfs", c, cwd)? {
            return Ok(false);
        }
        fs::write(&marker, want.to_string()).map_err(|e| e.to_string())?;
    }
    let intel = intel_shaders(p);
    if intel {
        r.log(vec!["[setup] intel_shaders is on: the shaders are translated with 64-bit floats lowered to 32-bit and no barriers in divergent branches (for Intel GPUs).".to_string()]);
    }
    let harness = |jobs: usize| {
        let mut c = if p.package.is_some() {
            Command::new(p.harness())
        } else {
            let mut c = Command::new("dotnet");
            c.arg(p.harness());
            c
        };
        c.arg("--batch").arg(p.corpus()).arg("--out").arg(p.spirv()).args(["--jobs", &jobs.to_string()]);
        if intel { c.args(["--no-float64", "--no-divergent-barriers"]); }
        // SPIR-V validation needs spirv-val from the Vulkan SDK, which players do not have (the release package never validates)
        if p.package.is_some() || (std::env::var_os("VULKAN_SDK").is_none() && which("spirv-val.exe").is_none()) {
            c.arg("--no-val");
        }
        c
    };
    // The harness survives translator crashes itself (it runs the translation in a child process and sets a crashing
    // shader aside, GitHub issue #46). If it still fails, once more with one job: it resumes from its journal.tsv.
    match r.run("shaders", "Translating the shaders to SPIR-V", harness(jobs), cwd) {
        Ok(true) => {}
        Ok(false) => return Ok(false),
        Err(e) => {
            r.log(vec![format!("The shader translation failed ({}); trying again with one job, from where it stopped.", e.lines().next().unwrap_or(""))]);
            if !r.run("shaders", "Translating the shaders to SPIR-V (again, one at a time)", harness(1), cwd)? {
                return Ok(false);
            }
        }
    }
    let path = p.spirv().join("results.tsv");
    let results = shader_results(&path).ok_or_else(|| format!("Missing or invalid shader results in {}", path.display()))?;
    let crashed = results.lines().filter(|l| l.split('\t').nth(4) == Some("crash")).count();
    if crashed > 0 {
        r.log(vec![format!("{crashed} shaders crashed the translator and were left out; the game draws without them (status \"crash\" in {}).",
                           crate::dump::fwd(&p.spirv().join("results.tsv")))]);
    }
    let rec = shader_record(p, crashed);
    fs::write(version_results(p), results).map_err(|e| format!("{}: {e}", version_results(p).display()))?;
    versions.insert(key.clone(), rec.clone());
    let mut stamp = rec;
    stamp["build"] = serde_json::Value::String(key);
    stamp["versions"] = serde_json::Value::Object(versions);
    write_shader_stamp(p, &stamp)?;
    // the corpus is only the extractor's output for the translator: several GB the game never reads
    let _ = fs::remove_dir_all(p.corpus());
    Ok(true)
}

fn run_steps(r: &Runner, p: &Paths, jobs: usize) -> Result<bool, String> {
    if let Some(tools) = &p.package {
        return run_package_steps(r, p, tools, jobs);
    }
    let repo = &p.repo;
    let py = p.python();
    if !python_ok(p) {
        let uv = find_tool(&["uv.exe"], &[local_appdata(r"Microsoft\WinGet\Links\uv.exe")]).ok_or("uv was not found. Install it (winget install astral-sh.uv) and press Set up again.")?;
        if !py.is_file() {
            let mut c = Command::new(&uv);
            c.args(["venv", "tools/.venv", "--python", "3.13"]);
            if !r.run("python", "Creating the Python environment (tools/.venv)", c, repo)? {
                return Ok(false);
            }
        }
        let mut c = Command::new(&uv);
        c.args(["pip", "install", "--python", "tools/.venv", "-r", "recomp/requirements.txt"]);
        if !r.run("python", "Installing the Python packages", c, repo)? {
            return Ok(false);
        }
    }
    if !exefs_ok(p) {
        let mut c = python_cmd(&py);
        c.arg("tools/nso/prepare_exefs.py").arg("--exefs").arg(&p.exefs).arg("--out").arg(p.plain_exefs());
        if let Some(b) = &p.base_exefs {
            c.arg("--base-exefs").arg(b);
        }
        if !r.run("exefs", "Reading the game code from your dump", c, repo)? {
            return Ok(false);
        }
    }
    if !libs_ok(p) || !mods_missing_lift_sites(p).is_empty() {
        r.log(left_out_notes(p).iter().map(|n| format!("Note: {n}")).collect());
        let sites = lift_sites_file(p)?;
        let mut c = Command::new("cmd.exe");
        c.args(["/d", "/c", "recomp\\scripts\\build_game.cmd", "fefw"]).env("NX_JOBS", jobs.to_string()).env("FEFW_SITES", &sites);
        if !r.run("lift", "Recompiling the game code (an hour or more the first time)", c, repo)? {
            return Ok(false);
        }
    }
    if !textures_ok(p) {
        let mut c = Command::new(powershell());
        c.args(["-NoProfile", "-ExecutionPolicy", "Bypass", "-File", "tools/textures/scripts/fetch_third_party.ps1"]);
        if !r.run("textures", "Fetching the texture transcoder sources (astc-encoder, bc7enc)", c, repo)? {
            return Ok(false);
        }
    }
    if !exe_ok(p) {
        let mut c = Command::new(powershell());
        c.args(["-NoProfile", "-ExecutionPolicy", "Bypass", "-File", "game-build\\scripts\\build_fefw.ps1", "-Jobs", &jobs.to_string(), "-LibDir"])
            .arg(p.libs());   // an OsStr argument: any folder name works
        if !r.run("exe", "Building ObeliskChamber.exe", c, repo)? {
            return Ok(false);
        }
    }
    if !p.harness().is_file() || !shaders_ok(p) {
        // The translator's sources are in the repo (tools/shaders/translate/NxShaderTranslator.csproj, derived from Ryubing's, MIT).
        let mut c = Command::new("dotnet");
        c.args(["build", "tools\\shaders\\harness\\SpirvHarness.csproj", "-c", "Release"]);
        if !r.run("harness", "Building the shader translator", c, repo)? {
            return Ok(false);
        }
    }
    if !shader_steps(r, p, jobs, repo)? {
        return Ok(false);
    }
    r.progress("ini", 0, 0, "Writing ObeliskChamber.ini");
    crate::settings::ensure_play_paths(&p.game_dir, p)?;
    r.log(vec![format!("ObeliskChamber.ini is in {}", crate::dump::fwd(&p.game_dir))]);
    Ok(true)
}

/// The file count of the complete RomFS of the supported version, as the game sets `[fs] romfs_files` (game-build/fefw/src/fefw_main.cpp).
const ROMFS_FILES: u64 = 252_686;

/// The bytes of update 131072's complete RomFS, as dumps quoted in GitHub issue 163 have it. 1.2.0's is not known yet. Dumps a
/// little under it have played without a reported problem (issue 394), so it only warns.
const ROMFS_BYTES_131072: u64 = 29_038_319_811;

/// `set`: `[fs] romfs_bytes` from the ini or the environment, which replaces the known size (not a positive number: no check).
fn short_dump_warning(build: &str, patch: bool, bytes: u64, set: Option<&str>) -> Option<String> {
    let want = match set {
        Some(s) => s.trim().parse::<u64>().unwrap_or(0),
        None if build == FIRST_BUILD => ROMFS_BYTES_131072,
        None => 0,
    };
    (!patch && bytes < want).then(|| {
        format!(
            "Your dump's game files are {} bytes smaller than expected. Set up goes on. If the game shows a black screen or crashes, dump the game again.",
            want - bytes
        )
    })
}

/// A `[fs]` key as the game would read it, from the environment (NXRT_FS_<KEY>) or the game's ini.
fn fs_setting(p: &Paths, key: &str) -> Option<String> {
    std::env::var(format!("NXRT_FS_{}", key.to_ascii_uppercase())).ok().filter(|v| !v.is_empty()).or_else(|| {
        let text = fs::read_to_string(crate::settings::game_ini(&p.game_dir)).ok()?;
        crate::ini::Ini::parse(&text).get("fs", key)
    })
}

/// Files and bytes in the dump's RomFS folder (links not followed). `go` is asked every 4096 entries; false stops the count (None).
fn romfs_count(dir: &Path, go: &dyn Fn(u64) -> bool) -> Option<(u64, u64)> {
    let (mut files, mut bytes, mut seen) = (0u64, 0u64, 0u64);
    let mut stack = vec![dir.to_path_buf()];
    while let Some(d) = stack.pop() {
        let Ok(rd) = fs::read_dir(&d) else { continue };
        for e in rd.flatten() {
            seen += 1;
            if seen % 4096 == 0 && !go(files) {
                return None;
            }
            let Ok(ft) = e.file_type() else { continue };
            if ft.is_symlink() {
                continue;
            }
            if ft.is_dir() {
                stack.push(e.path());
            } else if ft.is_file() {
                files += 1;
                bytes += e.metadata().map(|m| m.len()).unwrap_or(0);
            }
        }
    }
    Some((files, bytes))
}

/// Stops Set up early when the dump's RomFS is clearly incomplete, the check the game makes at its start (src/services/fs.cpp: fewer
/// than 95% of `[fs] romfs_files`), so a player hears it before a long build instead of at a crash. The count comes from the game's
/// ini or the environment (NXRT_FS_ROMFS_FILES) if set, else the supported version's; 0 turns the check off. The count and size are
/// logged either way, to compare dumps. After metrist38/fefw-recomp #300 (GPL-3), with the game's own threshold and setting.
/// Ok(false): paused while counting.
fn check_romfs(r: &Runner, p: &Paths) -> Result<bool, String> {
    let set = fs_setting(p, "romfs_files");
    // as the game reads it (config_get_int): set but not a positive number turns the check off
    let want = match set {
        Some(s) => s.trim().parse::<i64>().ok().filter(|&n| n > 0).map(|n| n as u64).unwrap_or(0),
        None => ROMFS_FILES,
    };
    if want == 0 {
        r.log(vec!["RomFS check off ([fs] romfs_files)".into()]);
        return Ok(true);
    }
    let step = if p.package.is_some() { PACKAGE_STEPS[0].0 } else { STEPS[0].0 };
    r.progress(step, 0, want, "Checking the game's files (RomFS)");
    let counted = romfs_count(&p.romfs, &|n| {
        r.progress(step, n.min(want), want, "Checking the game's files (RomFS)");
        !r.shared.cancel.load(Ordering::SeqCst)
    });
    let Some((files, bytes)) = counted else { return Ok(false) };
    r.log(vec![format!("RomFS {}: {files} files, {bytes} bytes (complete: {want} files)", crate::dump::fwd(&p.romfs))]);
    if files < want * 95 / 100 {
        return Err(format!(
            "The game's files are incomplete: the RomFS folder {} has {files} files, the complete RomFS of this version has {want}. Use the romfs of the update (updates/<version>/romfs, with the base game's files merged in), not the base game's, and make sure the dump or copy finished; then run Set up again. (To skip this check, set [fs] romfs_files = 0 in ObeliskChamber.ini.)",
            crate::dump::fwd(&p.romfs)
        ));
    }
    if want == ROMFS_FILES {
        if let Some(w) = short_dump_warning(&p.build, p.romfs_patch.is_some(), bytes, fs_setting(p, "romfs_bytes").as_deref()) {
            r.warn(&w);
        }
    }
    Ok(true)
}

/// Runs the whole setup on this thread. Returns the final progress (done, cancelled or error).
pub fn run(shared: &Arc<Shared>, p: &Paths, jobs: usize, emit: &(dyn Fn(Progress) + Sync), emit_log: &(dyn Fn(Vec<String>) + Sync)) -> Progress {
    let _ = fs::create_dir_all(p.repo.join("work"));
    let file = fs::OpenOptions::new().create(true).append(true).open(p.log()).ok();
    let r = Runner { shared, emit, emit_log, log_file: Mutex::new(file), log_path: p.log() };
    r.log(vec![format!("--- setup: dump exefs {}, romfs {}", crate::dump::fwd(&p.exefs), crate::dump::fwd(&p.romfs))]);
    shared.warnings.lock().unwrap().clear();
    let _awake = crate::preflight::KeepAwake::new();
    let checked = check_romfs(&r, p).map(|go| {
        if go {
            for w in crate::preflight::warnings(&tools_bin(p)) {
                r.warn(w);
            }
        }
        go
    });
    let mut end = match checked.and_then(|go| if go { run_steps(&r, p, jobs) } else { Ok(false) }) {
        Ok(true) => Progress { state: "done".into(), message: "Setup finished. Press Play.".into(), ..Default::default() },
        Ok(false) => Progress { state: "cancelled".into(), message: "Paused. Set up continues where it stopped.".into(), ..Default::default() },
        Err(e) => {
            r.log(vec![format!("error: {e}")]);
            Progress { state: "error".into(), message: e, ..Default::default() }
        }
    };
    if p.package.is_some() {
        settle_rebuild(p);
    }
    end.warnings = shared.warnings.lock().unwrap().clone();
    *shared.progress.lock().unwrap() = end.clone();
    end
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn romfs_count_counts_files_and_bytes() {
        let d = std::env::temp_dir().join(format!("oc-romfs-count-{}", std::process::id()));
        let _ = fs::remove_dir_all(&d);
        fs::create_dir_all(d.join("a/b")).unwrap();
        fs::write(d.join("a/x.bin"), b"123").unwrap();
        fs::write(d.join("a/b/y.bin"), b"45").unwrap();
        assert_eq!(romfs_count(&d, &|_| true), Some((2, 5)));
        let _ = fs::remove_dir_all(&d);
    }

    #[test]
    fn exefs_stamp_sees_patches_in_nested_folders() {
        let d = std::env::temp_dir().join(format!("oc-exefs-stamp-{}", std::process::id()));
        let _ = fs::remove_dir_all(&d);
        fs::create_dir_all(d.join("exefs/1.1.0/sub")).unwrap();
        fs::create_dir_all(d.join("exefs/.git")).unwrap();
        fs::write(d.join("exefs/top.ips"), b"1").unwrap();
        fs::write(d.join("exefs/1.1.0/sub/deep.pchtxt"), b"2").unwrap();
        fs::write(d.join("exefs/.git/x"), b"3").unwrap();
        let mut files = Vec::new();
        exefs_files_stamped(&d.join("exefs"), &mut files);
        let mut names: Vec<String> = files.iter().map(|f| f.0.file_name().unwrap().to_string_lossy().into_owned()).collect();
        names.sort();
        assert_eq!(names, vec!["deep.pchtxt", "top.ips"]);
        let _ = fs::remove_dir_all(&d);
    }

    #[test]
    fn missing_or_empty_shaders_are_counted() {
        let d = std::env::temp_dir().join(format!("oc-missing-spv-{}", std::process::id()));
        let _ = fs::remove_dir_all(&d);
        fs::create_dir_all(&d).unwrap();
        let row = |h: &str, status: &str| format!("{h}\tg\tvs\t1\t{status}\t1.0\t4\n");
        let text = "hash\tgroup\tstage\tstages_using\tstatus\tms\tspv_bytes\n".to_string()
            + &row("aa", "ok") + &row("bb", "ok-retry") + &row("cc", "invalid") + &row("dd", "crash") + &row("ee", "unsupported");
        fs::write(d.join("results.tsv"), text).unwrap();
        assert_eq!(missing_spv(&d, &d.join("results.tsv")), Some(3));
        for h in ["aa", "bb", "cc"] {
            fs::write(d.join(format!("{h}.spv")), b"spv!").unwrap();
        }
        assert_eq!(missing_spv(&d, &d.join("results.tsv")), Some(0));
        fs::write(d.join("bb.spv"), b"").unwrap();
        assert_eq!(missing_spv(&d, &d.join("results.tsv")), Some(1));
        let _ = fs::remove_dir_all(&d);
    }

    #[test]
    fn short_dumps_are_warned_about() {
        let w = |build: &str, patch, bytes| short_dump_warning(build, patch, bytes, None);
        assert!(w(FIRST_BUILD, false, ROMFS_BYTES_131072).is_none());
        assert!(w(FIRST_BUILD, false, ROMFS_BYTES_131072 + 5).is_none());
        assert!(w(FIRST_BUILD, false, ROMFS_BYTES_131072 - 7).unwrap().contains(" 7 bytes"));
        // no known total for 1.2.0, and a patch dump is split over two folders
        assert!(w("BDE67CF40E0FE77113188F3AA9D01DD545C6B536", false, 1).is_none());
        assert!(w(FIRST_BUILD, true, 1).is_none());
        // [fs] romfs_bytes: 0 turns it off, a number replaces the known size
        assert!(short_dump_warning(FIRST_BUILD, false, 1, Some("0")).is_none());
        assert!(short_dump_warning(FIRST_BUILD, false, 1, Some("3")).unwrap().contains(" 2 bytes"));
    }

    #[test]
    fn lighting_keeps_existing_edits_and_records_a_missing_runtime_once() {
        let root = std::env::temp_dir().join(format!("fefw-lighting-marker-{}", std::process::id()));
        let p = Paths {
            repo: root.join("repo"), exefs: root.join("dump"), base_exefs: None, romfs: root.join("romfs"),
            romfs_patch: None, build: FIRST_BUILD.into(), dlc: None, game_dir: root.join("play"), package: None, lighting_edit: true,
        };
        fs::create_dir_all(p.edited()).unwrap();
        let with = serde_json::json!({ "tool": "1", "shaders": "2" });
        let without = serde_json::json!({ "tool": "1", "shaders": "2", "no_vc_runtime": true });
        assert!(lighting_current(&p, &with, &with));
        assert!(lighting_current(&p, &without, &without));
        assert!(!lighting_current(&p, &with, &without)); // old stamp, no edit: record the missing runtime once
        fs::write(p.edited().join("edited.spv"), b"old").unwrap();
        assert!(lighting_current(&p, &with, &without)); // removed later: what was made stays
        assert!(!lighting_current(&p, &without, &with)); // installed later: make it now
        assert!(!lighting_current(&p, &serde_json::json!({ "tool": "0", "shaders": "2" }), &with));
        fs::remove_dir_all(root).unwrap();
    }

    #[test]
    fn progress_lines() {
        assert_eq!(ninja_progress("[12/345] Building CXX object x.obj"), Some((12, 345)));
        assert_eq!(ninja_progress("[ 3/ 9] x"), Some((3, 9)));
        assert_eq!(ninja_progress("no"), None);
        assert_eq!(tool_progress("scan: 5 10"), Some((5, 10)));
    }

    #[test]
    fn mod_build_ids() {
        let main = "DB93B0125F4850601D61C3EDDE012F8EB2ECFE77000000000000000000000000";
        assert!(same_build("DB93B0125F4850601D61C3EDDE012F8EB2ECFE77", main));
        assert!(same_build("db93b0125f4850601d61c3edde012f8eb2ecfe77", main));
        assert!(!same_build("DB93B0125F485060", main)); // the digits after it are not all zeros
        assert!(!same_build("DB93B012", main)); // too short to name a build
        assert!(!same_build("45EAC7636FFC32C7", main));
        assert!(same_build("45EAC7636FFC32C7", "")); // no build ID known: assume it
    }

    /// Without the lighting tool, the edit it made last time goes (it may be from an older translation); other edited modules stay.
    #[test]
    fn missing_lighting_tool_removes_its_old_edit() {
        let root = std::env::temp_dir().join(format!("fefw-lighting-stale-{}", std::process::id()));
        let _ = fs::remove_dir_all(&root);
        let p = Paths {
            repo: root.join("repo"),
            exefs: root.join("dump"),
            base_exefs: None,
            romfs: root.join("base_romfs"),
            romfs_patch: None,
            build: FIRST_BUILD.into(),
            dlc: None,
            game_dir: root.join("play"),
            package: None,
            lighting_edit: true,
        };
        fs::create_dir_all(p.edited()).unwrap();
        fs::write(p.edited().join("0123456789abcdef.spv"), b"old").unwrap();
        fs::write(p.edited().join("fedcba9876543210.spv"), b"own").unwrap();
        fs::write(p.edited().join("edit.json"), r#"{"tool_version": 4, "shaders": {"0123456789abcdef": {}, "../x": {}}, "left_alone": {}}"#).unwrap();
        assert_eq!(remove_tool_edits(&p, true), 1);
        assert!(p.edited().join("edit.json").exists()); // kept: it may say why the tool stopped
        fs::write(p.edited().join("0123456789abcdef.spv"), b"old").unwrap();
        assert_eq!(remove_tool_edits(&p, false), 1);
        assert!(!p.edited().join("0123456789abcdef.spv").exists());
        assert!(p.edited().join("fedcba9876543210.spv").exists());
        assert!(!p.edited().join("edit.json").exists());
        assert_eq!(remove_tool_edits(&p, false), 0); // no report: nothing to remove
        let _ = fs::remove_dir_all(&root);
    }

    /// A new install has no shader_cache folder when translate_shaders first writes the stamp.
    #[test]
    fn shader_stamp_on_a_new_install() {
        let root = std::env::temp_dir().join(format!("fefw-stamp-new-{}", std::process::id()));
        let _ = fs::remove_dir_all(&root);
        let p = Paths {
            repo: root.join("repo"),
            exefs: root.join("dump"),
            base_exefs: None,
            romfs: root.join("base_romfs"),
            romfs_patch: None,
            build: FIRST_BUILD.into(),
            dlc: None,
            game_dir: root.join("play"),
            package: None,
            lighting_edit: false,
        };
        assert!(!p.shader_stamp().parent().unwrap().exists());
        write_shader_stamp(&p, &serde_json::json!({ "complete": false })).unwrap();
        assert_eq!(read_shader_stamp(&p)["complete"], serde_json::json!(false));
        let _ = fs::remove_dir_all(&root);
    }

    /// Two versions' translated shaders: after both were translated once, a switch puts the other's results.tsv back without
    /// translating; another translator build, or translator options, make the other version count as not translated.
    #[test]
    fn shaders_per_version() {
        let root = std::env::temp_dir().join(format!("fefw-shaders-test-{}", std::process::id()));
        let _ = fs::remove_dir_all(&root);
        let mk = |build: &str, patch: Option<PathBuf>| Paths {
            repo: root.join("repo"),
            exefs: root.join("dump"),
            base_exefs: None,
            romfs: root.join("base_romfs"),
            romfs_patch: patch,
            build: build.into(),
            dlc: None,
            game_dir: root.join("play"),
            package: None,
            lighting_edit: false,
        };
        let old = mk(FIRST_BUILD, None);
        let new = mk("BDE67CF40E0FE77113188F3AA9D01DD545C6B536", Some(root.join("patch_romfs")));
        fs::create_dir_all(old.spirv()).unwrap();
        fs::create_dir_all(old.shader_stamp().parent().unwrap()).unwrap();
        fs::write(old.spirv().join("journal.tsv"), "# spirv_harness journal\t1\tabc\t--no-val\n").unwrap();
        // as translate_shaders leaves it: the version's results kept beside results.tsv, its record active and under "versions"
        let finish = |p: &Paths, results: &str| {
            fs::write(p.spirv().join("results.tsv"), results).unwrap();
            fs::copy(p.spirv().join("results.tsv"), version_results(p)).unwrap();
            let mut v = read_shader_stamp(p);
            let mut versions = match v["versions"].take() { serde_json::Value::Object(m) => m, _ => serde_json::Map::new() };
            versions.insert(shader_key(p), shader_record(p, 0));
            let mut top = shader_record(p, 0);
            top["build"] = serde_json::Value::String(shader_key(p));
            top["versions"] = serde_json::Value::Object(versions);
            fs::write(p.shader_stamp(), top.to_string()).unwrap();
        };
        assert!(!shaders_ok(&old));
        let old_rows = "hash\tgroup\tstage\tstages_using\tstatus\tms\tspv_bytes\nold\tg\tvs\t1\tunsupported\t1\t0\n";
        let new_rows = "hash\tgroup\tstage\tstages_using\tstatus\tms\tspv_bytes\nnew\tg\tvs\t1\tcrash\t1\t0\n";
        finish(&old, old_rows);
        assert!(shaders_ok(&old));
        assert!(!shaders_ok(&new));
        finish(&new, new_rows);
        assert!(shaders_ok(&new));
        assert!(shaders_ok(&old)); // its record and results are kept
        for (p, list) in [(&new, new.spirv().join("results.tsv")), (&old, version_results(&old))] {
            let good = fs::read(&list).unwrap();
            for invalid in [b"".as_slice(), b"\xff", b" \n", b"hash\tgroup\tstage\tstages_using\tstatus\n"] {
                fs::write(&list, invalid).unwrap();
                assert!(!shaders_ok(p), "accepted {invalid:?} in {list:?}");
            }
            fs::write(&list, good).unwrap();
            assert!(shaders_ok(p));
        }
        let shared = Arc::new(Shared::default());
        let (emit, emit_log) = (|_: Progress| {}, |_: Vec<String>| {});
        let r = Runner { shared: &shared, emit: &emit, emit_log: &emit_log, log_file: Mutex::new(None), log_path: root.join("setup.log") };
        // A bad saved list must not displace another version's good active list or change the active stamp.
        fs::write(version_results(&old), b"").unwrap();
        use_version_shaders(&r, &old).unwrap();
        assert_eq!(fs::read_to_string(new.spirv().join("results.tsv")).unwrap(), new_rows);
        assert_eq!(read_shader_stamp(&new)["build"].as_str(), Some(new.build.as_str()));
        fs::write(version_results(&old), old_rows).unwrap();
        // A failed switch leaves the old list intact and neither version marked active.
        let blocked = old.spirv().join("results.tsv.tmp");
        fs::create_dir(&blocked).unwrap();
        assert!(use_version_shaders(&r, &old).is_err());
        assert_eq!(fs::read_to_string(new.spirv().join("results.tsv")).unwrap(), new_rows);
        let interrupted = read_shader_stamp(&new);
        assert_eq!(interrupted["complete"], false);
        assert_eq!(interrupted["versions"].as_object().unwrap().len(), 2);
        fs::remove_dir(blocked).unwrap();
        use_version_shaders(&r, &old).unwrap();
        assert_eq!(fs::read_to_string(old.spirv().join("results.tsv")).unwrap(), old_rows);
        assert_eq!(read_shader_stamp(&old)["build"].as_str(), Some(FIRST_BUILD));
        assert!(shaders_ok(&old) && shaders_ok(&new));
        // a translation of the other version that stopped: the stamp says not complete, results.tsv may be anything
        let mut v = read_shader_stamp(&old);
        let versions = v["versions"].take();
        fs::write(old.shader_stamp(), serde_json::json!({ "complete": false, "versions": versions }).to_string()).unwrap();
        fs::write(old.spirv().join("results.tsv"), "other\n").unwrap();
        use_version_shaders(&r, &old).unwrap();
        assert_eq!(fs::read_to_string(old.spirv().join("results.tsv")).unwrap(), old_rows);
        assert!(shaders_ok(&old));
        // the harness started over (another translator build or other options: a new journal line): the version that is not active
        // is translated again
        fs::write(old.spirv().join("journal.tsv"), "# spirv_harness journal\t1\tdef\t--no-val\n").unwrap();
        assert!(shaders_ok(&old));
        assert!(!shaders_ok(&new));
        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn python_runs_isolated_and_in_utf8() {
        let c = python_cmd(Path::new("python"));
        assert_eq!(c.get_args().collect::<Vec<_>>(), ["-I", "-X", "utf8"]);
    }

    /// A run folder with one code mod: its sites are reported until the exe's site list has them, and the lift's list adds them.
    #[test]
    fn mod_sites_against_the_build() {
        let root = std::env::temp_dir().join(format!("fefw-sites-test-{}", std::process::id()));
        let _ = fs::remove_dir_all(&root);
        let repo = root.join("repo");
        let game = root.join("play");
        let p = Paths {
            repo: repo.clone(),
            exefs: root.join("dump"),
            base_exefs: None,
            romfs: root.join("dump"),
            romfs_patch: None,
            build: String::new(),
            dlc: None,
            game_dir: game.clone(),
            package: None,
            lighting_edit: false,
        };
        // main's NSO header with its build ID at +0x40
        let mut nso = vec![0u8; 0x60];
        nso[0x18..0x1C].copy_from_slice(&0x0200_0000u32.to_le_bytes()); // .text size: main's code covers every site below
        nso[0x40..0x54].copy_from_slice(&[0xDB, 0x93, 0xB0, 0x12, 0x5F, 0x48, 0x50, 0x60, 0x1D, 0x61, 0xC3, 0xED, 0xDE, 0x01, 0x2F, 0x8E, 0xB2, 0xEC, 0xFE, 0x77]);
        fs::create_dir_all(p.plain_exefs()).unwrap();
        fs::write(p.plain_exefs().join("main"), &nso).unwrap();
        let own = repo.join("recomp").join("games").join("fefw").join("builds").join(FIRST_BUILD).join("main.sites");
        fs::create_dir_all(own.parent().unwrap()).unwrap();
        fs::write(&own, "# hook sites of main\ninline 0x71007bf1c0\nmidhook 0x710188bd30\n").unwrap();
        let ex = game.join("mods").join("Some_Mod").join("exefs");
        fs::create_dir_all(&ex).unwrap();
        fs::write(
            ex.join("some.sites"),
            "@nsobid DB93B0125F4850601D61C3EDDE012F8EB2ECFE77\nmidhook 0x710188bd30   # in main.sites already\nmidhook 0x71016f21f4\n",
        )
        .unwrap();
        // a mod for another game build is left out
        let other = game.join("mods").join("Old_Mod").join("exefs");
        fs::create_dir_all(&other).unwrap();
        fs::write(other.join("old.sites"), "@nsobid 45EAC7636FFC32C7\nmidhook 0x7100001000\n").unwrap();

        assert_eq!(mod_sites(&p).0.len(), 2); // the two midhooks of Some_Mod
        assert!(mod_sites(&p).1.is_empty());
        // no exe list yet: nothing to compare with
        assert!(mods_missing_sites(&p).is_empty());
        // no lift list yet: compared with base main.sites, missing Some_Mod's new site
        assert_eq!(mods_missing_lift_sites(&p), vec!["Some_Mod".to_string()]);
        let list = p.exe().with_extension("sites");
        fs::create_dir_all(list.parent().unwrap()).unwrap();
        fs::write(&list, fs::read_to_string(&own).unwrap()).unwrap();
        assert_eq!(mods_missing_sites(&p), vec!["Some_Mod".to_string()]);

        let lift = lift_sites_file(&p).unwrap();
        let text = fs::read_to_string(&lift).unwrap();
        assert!(text.contains("midhook 0x71016f21f4   # Some_Mod/exefs/some.sites:3"));
        assert_eq!(text.matches("0x710188bd30").count(), 1); // not added twice
        assert!(!text.contains("0x7100001000"));
        // libraries lifted from that list: nothing missing in lift step
        fs::create_dir_all(p.libs()).unwrap();
        fs::write(p.libs().join("main.sites"), &text).unwrap();
        assert!(mods_missing_lift_sites(&p).is_empty());
        for m in MODULES {
            fs::write(p.libs().join(format!("fefw_{m}.lib")), []).unwrap();
        }
        fs::write(p.libs().join("main.build"), FIRST_BUILD).unwrap();
        fs::write(p.libs().join("main.hooks.cpp"), []).unwrap();
        assert!(!libs_ok(&p)); // interrupted between generating the list and finishing the library
        let ready = p.libs().join("main.hooks.ready");
        fs::write(&ready, FIRST_BUILD).unwrap();
        assert!(!libs_ok(&p)); // main is ready but another library may still be compiling
        fs::write(p.libs().join("modules.ready"), FIRST_BUILD).unwrap();
        assert!(libs_ok(&p));
        let required = fs::read(&own).unwrap();
        fs::write(&own, "midhook 0x71007bf1c0\n").unwrap(); // same address, different kind
        fs::write(&ready, FIRST_BUILD).unwrap();
        assert!(!libs_ok(&p));
        fs::write(&own, required).unwrap();
        fs::write(&ready, "wrong build").unwrap();
        assert!(!libs_ok(&p));
        fs::write(&ready, FIRST_BUILD).unwrap();
        assert!(libs_ok(&p));
        // the exe built from that list: nothing missing any more
        fs::write(&list, &text).unwrap();
        assert!(mods_missing_sites(&p).is_empty());

        // a mod whose .sites file cannot be used adds no sites and is named, with the release script's messages; other mods keep theirs
        let good = game.join("mods").join("Pack").join("_Off_Mod").join("exefs"); // nested and switched off: its sites count too
        fs::create_dir_all(&good).unwrap();
        fs::write(good.join("g.sites"), "# caf\u{e9}\n@nsobid DB93B0125F4850601D61C3EDDE012F8EB2ECFE77\ninline 0x7100000800\n").unwrap();
        let bad = ex.join("bad.sites");
        let us = "@nsobid DB93B0125F4850601D61C3EDDE012F8EB2ECFE77\n";
        let check = |text: &str, want: &str| {
            fs::write(&bad, text).unwrap();
            let (sites, left) = mod_sites(&p);
            assert_eq!(sites, vec![("Pack/_Off_Mod/exefs/g.sites:3".to_string(), "inline".to_string(), 0x71_0000_0800)], "{text}");
            assert_eq!(left.len(), 1);
            assert_eq!(left[0].0, "Some_Mod");
            assert!(left[0].1.contains(want), "{}", left[0].1);
            assert_eq!(missing_sites_detail(&p), format!("new hook sites from Pack/_Off_Mod: Set up lifts the game with them; the hooks of Some_Mod are left out: {}", left[0].1));
            // Set up goes on: the lift's list has the good mod's site only
            let list = fs::read_to_string(lift_sites_file(&p).unwrap()).unwrap();
            assert!(list.contains("0x7100000800") && !list.contains("0x71016f21f4"));
        };
        // a kind a mod cannot add here (another port's, or a later one) is skipped, not a problem (fefw-recomp issue #165), nor is a bad
        // line in a file for another version of the game
        for text in [format!("{us}patch 0x7100000000\ndynimm 0x7100000004\n"), "midhook zz\n@nsobid 45EAC7636FFC32C7\n".to_string()] {
            fs::write(&bad, text).unwrap();
            assert!(mod_sites(&p).1.is_empty());
        }
        check(&format!("{us}midhook zz\n"), "bad.sites:2: expected \"<kind> <guest address in hex>\"");
        check(&format!("{us}midhook 0x{MAIN_BASE:017x}\n"), "bad.sites:2: expected");
        check("midhook 0x71016f21f4\n", "Some_Mod/exefs/bad.sites has no @nsobid line");
        check("@nsobid\n", "bad.sites:1: @nsobid takes one build ID");
        check(&format!("{us}midhook 0x71016f21f2\n"), "is not an instruction address in main");
        // main's code: .text at memory offset 0 with 0x1000 bytes (NSO header +0x14 / +0x18)
        nso[0x18..0x1C].copy_from_slice(&0x1000u32.to_le_bytes());
        fs::write(p.plain_exefs().join("main"), &nso).unwrap();
        fs::remove_file(ex.join("some.sites")).unwrap();
        check(&format!("{us}midhook 0x7100002000\n"), "0x7100002000 is outside main's code");
        // the Mods page judges by the main of the last Set up; without one it says nothing
        assert!(hooks_left_out(&game, &p.mods()).is_empty());
        fs::create_dir_all(game.join("exefs")).unwrap();
        fs::write(game.join("exefs").join("main"), &nso).unwrap();
        assert_eq!(hooks_left_out(&game, &p.mods()), mod_sites(&p).1);
        let _ = fs::remove_dir_all(&root);
    }
}
