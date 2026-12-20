//! What the window does, without the window: settings, the scan (a dry-run merge plus the code report), the merge, removing the
//! merged mod. Runs on a worker thread; the window shows the results.

use obelisk_modmerge::code::{self, build_of_mods, built_in_sites};
use obelisk_modmerge::folder::{self, Dump, FolderReport, SavedPick, MARKER};
use obelisk_modmerge::host::{self, Host, Kind};
use obelisk_modmerge::merge3::Pick;
use std::collections::HashMap;
use std::fs;
use std::path::{Path, PathBuf};

/// What the player set: kept in fateloom.ini beside the program (or in %APPDATA%\Fateloom when that folder cannot be written).
#[derive(Clone, Debug, Default, PartialEq)]
pub struct Settings {
    pub mods: String,
    pub romfs: String,
    /// An update's RomFS of only the files it changed (a patch dump), else empty.
    pub romfs_patch: String,
    /// ObeliskChamber.exe: needed to capture code mods' table edits; empty = merge data mods only.
    pub exe: String,
    /// [fs] mod_priority = last: the mod sorted last wins, and the merged mod is zz-Merged (ObeliskChamber only).
    pub last_wins: bool,
    /// Where the player plays: the mods folder is read by that program's rules.
    pub host: Choice,
}

/// What the player picks. Fortune's Weave is a Switch 2 game: of the emulators only Eden's Switch 2 forks run it (Ryujinx and
/// the Switch 1 yuzu forks don't), and those keep yuzu's mod rules.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum Choice {
    #[default]
    ObeliskChamber,
    FefwRecomp,
    EmblemWeave,
    EdenFamily,
}

/// (choice, button text, hover text, settings key)
pub const RECOMPS: [(Choice, &str, &str, &str); 3] = [
    (Choice::ObeliskChamber, "ObeliskChamber", "the ObeliskChamber PC port", "obeliskchamber"),
    (Choice::FefwRecomp, "fefw-recomp", "the fefw-recomp PC port", "fefw-recomp"),
    (Choice::EmblemWeave, "EmblemWeave", "EmblemWeave (it carries its own fefw-recomp)", "emblemweave"),
];
pub const EMULATORS: [(Choice, &str, &str, &str); 1] =
    [(Choice::EdenFamily, "Eden family", "Eden's Switch 2 forks: Eglantine, Lichii, Fortune's Eden, Orchid, Fritchii and others", "yuzu")];

impl Choice {
    pub fn kind(self) -> Kind {
        match self {
            Choice::ObeliskChamber => Kind::ObeliskChamber,
            Choice::FefwRecomp => Kind::FefwRecomp,
            Choice::EmblemWeave => Kind::EmblemWeave,
            Choice::EdenFamily => Kind::YuzuFamily,
        }
    }
    pub fn is_emulator(self) -> bool {
        self == Choice::EdenFamily
    }
    fn key(self) -> &'static str {
        RECOMPS.iter().chain(EMULATORS.iter()).find(|c| c.0 == self).map(|c| c.3).unwrap_or("obeliskchamber")
    }
    fn from_key(v: &str) -> Choice {
        // a "ryujinx" from an older Fateloom: Ryujinx can't run the game, the Eden family is the nearest
        if v == "ryujinx" {
            return Choice::EdenFamily;
        }
        RECOMPS.iter().chain(EMULATORS.iter()).find(|c| c.3 == v).map(|c| c.0).unwrap_or_default()
    }
}

impl Settings {
    pub fn file() -> PathBuf {
        let beside = std::env::current_exe().ok().and_then(|e| e.parent().map(|d| d.join("fateloom.ini")));
        if let Some(p) = &beside {
            if p.is_file() || fs::OpenOptions::new().create(true).append(true).open(p).map(|_| { let _ = fs::remove_file(p); }).is_ok() {
                return p.clone();
            }
        }
        let dir = std::env::var_os("APPDATA").map(PathBuf::from).unwrap_or_else(std::env::temp_dir).join("Fateloom");
        let _ = fs::create_dir_all(&dir);
        dir.join("fateloom.ini")
    }

    pub fn load() -> Settings {
        // a first start offers the emulators first (most players); a settings file from before this choice was ObeliskChamber's
        let mut s = Settings { host: Choice::EdenFamily, ..Default::default() };
        if let Ok(t) = fs::read_to_string(Self::file()) {
            s.host = Choice::ObeliskChamber;
            for line in t.lines() {
                let Some((k, v)) = line.split_once('=') else { continue };
                let v = v.trim().to_string();
                match k.trim() {
                    "mods" => s.mods = v,
                    "romfs" => s.romfs = v,
                    "romfs_patch" => s.romfs_patch = v,
                    "exe" => s.exe = v,
                    "mod_priority" => s.last_wins = v == "last",
                    "plays_on" => s.host = Choice::from_key(&v),
                    _ => {}
                }
            }
        }
        s
    }

    pub fn save(&self) {
        let t = format!(
            "# Fateloom settings\nplays_on = {}\nmods = {}\nromfs = {}\nromfs_patch = {}\nexe = {}\nmod_priority = {}\n",
            self.host.key(),
            self.mods,
            self.romfs,
            self.romfs_patch,
            self.exe,
            if self.last_wins { "last" } else { "first" }
        );
        let _ = fs::write(Self::file(), t);
    }

    /// Fills the folders from an ObeliskChamber.ini ([fs] romfs, romfs_patch, mods, mod_priority; relative paths are from the ini's
    /// folder, where the game runs). The 1.2.0 layout keeps 131072's mods in mods-131072: the player picks that by hand.
    pub fn from_game_ini(&mut self, ini: &Path) -> Result<(), String> {
        let t = fs::read_to_string(ini).map_err(|e| format!("{}: {e}", ini.display()))?;
        let dir = ini.parent().unwrap_or(Path::new("."));
        let abs = |v: &str| {
            let p = Path::new(v);
            if p.is_absolute() { p.to_path_buf() } else { dir.join(p) }
        };
        let (mut section, mut mods, mut romfs, mut patch, mut prio) = (String::new(), None, None, None, None);
        for line in t.trim_start_matches('\u{feff}').lines() {
            let line = line.split([';', '#']).next().unwrap_or("").trim();
            if let Some(s) = line.strip_prefix('[').and_then(|l| l.strip_suffix(']')) {
                section = s.trim().to_ascii_lowercase();
                continue;
            }
            let Some((k, v)) = line.split_once('=') else { continue };
            if section != "fs" {
                continue;
            }
            let v = v.trim().trim_matches('"').to_string();
            match k.trim().to_ascii_lowercase().as_str() {
                "mods" => mods = Some(v),
                "romfs" => romfs = Some(v),
                "romfs_patch" => patch = Some(v),
                "mod_priority" => prio = Some(v),
                _ => {}
            }
        }
        self.mods = abs(mods.as_deref().unwrap_or("mods")).display().to_string();
        self.romfs = abs(romfs.as_deref().unwrap_or("game/romfs")).display().to_string();
        self.romfs_patch = patch.filter(|p| !p.is_empty()).map(|p| abs(&p).display().to_string()).unwrap_or_default();
        self.last_wins = prio.as_deref() == Some("last");
        // ObeliskChamber.ini, or fefw.ini of fefw-recomp / EmblemWeave (same [fs] keys)
        let fefw = ini.file_name().is_some_and(|n| n.eq_ignore_ascii_case("fefw.ini"));
        if !fefw {
            self.host = Choice::ObeliskChamber;
        } else if self.host == Choice::ObeliskChamber || self.host.is_emulator() {
            self.host = Choice::FefwRecomp;
        }
        let exe = dir.join("ObeliskChamber.exe");
        if exe.is_file() {
            self.exe = exe.display().to_string();
        }
        Ok(())
    }

    pub fn out_name(&self) -> &'static str {
        if self.last_wins() { "zz-Merged" } else { "00-Merged" }
    }

    /// Emulators always give a file to the first mod in name order.
    pub fn last_wins(&self) -> bool {
        match self.kind() {
            Kind::ObeliskChamber => self.last_wins,
            k => matches!(k, Kind::FefwRecomp | Kind::EmblemWeave),
        }
    }

    pub fn kind(&self) -> Kind {
        self.host.kind()
    }

    /// The emulator's own settings that switch mods off, found from where its mods folder is: yuzu family
    /// `<user>/load/<title>` -> `<user>/config/qt-config.ini`; Ryujinx `<data>/mods/contents/<title>` ->
    /// `<data>/games/<title>/mods.json`.
    /// On Linux the yuzu family keeps its settings in `~/.config/<name>/` instead, so both are tried: the first that exists.
    pub fn emulator_switches(&self) -> Option<PathBuf> {
        let root = self.mods_root();
        match self.kind() {
            Kind::ObeliskChamber | Kind::FefwRecomp | Kind::EmblemWeave => None,
            Kind::YuzuFamily => {
                let user = root.ancestors().find(|a| a.file_name().is_some_and(|n| n.eq_ignore_ascii_case("load")))?.parent()?;
                let mut tries = vec![user.join("config").join("qt-config.ini")];
                if let Some(name) = user.file_name() {
                    let cfg = std::env::var_os("XDG_CONFIG_HOME").map(PathBuf::from).or_else(|| std::env::var_os("HOME").map(|h| PathBuf::from(h).join(".config")));
                    if let Some(c) = cfg {
                        tries.push(c.join(name).join("qt-config.ini"));
                    }
                }
                Some(tries.iter().find(|p| p.is_file()).cloned().unwrap_or_else(|| tries[0].clone()))
            }
            Kind::Ryujinx => {
                let title = root.file_name()?.to_string_lossy().to_lowercase();
                let data = root.ancestors().find(|a| a.file_name().is_some_and(|n| n.eq_ignore_ascii_case("mods")))?.parent()?;
                Some(data.join("games").join(title).join("mods.json"))
            }
        }
    }

    /// Sets the rules of the program the player plays on for this process; says what was read.
    pub fn apply_host(&self) -> String {
        let mut h = Host { kind: self.kind(), ..Default::default() };
        let note = match (self.kind(), self.emulator_switches()) {
            (Kind::ObeliskChamber | Kind::FefwRecomp | Kind::EmblemWeave, _) => String::new(),
            (_, None) => "Could not tell which emulator folder this is, so every mod counts as switched on.".into(),
            (k, Some(p)) => match fs::read_to_string(&p) {
                Ok(t) => {
                    if k == Kind::Ryujinx {
                        (h.off, h.off_paths) = host::ryujinx_disabled(&t);
                    } else {
                        h.off = host::yuzu_disabled(&t, &self.mods_root());
                    }
                    format!("Read the emulator's mod switches ({} switched off).", h.off.len())
                }
                // Ryujinx writes mods.json only once a mod is switched; yuzu's file may sit elsewhere
                Err(_) if k == Kind::Ryujinx => String::new(),
                Err(_) => format!("Could not read the emulator's settings ({}), so every mod counts as switched on.", p.display()),
            },
        };
        host::set(h);
        note
    }

    /// Mods folders of emulators installed in the usual places that hold a mod with game data tables (romfs/GameData).
    pub fn find_emulator_mods(kind: Kind) -> Vec<PathBuf> {
        host::set(Host { kind, ..Default::default() });
        let mut roots: Vec<PathBuf> = Vec::new();
        for var in ["APPDATA", "XDG_DATA_HOME"] {
            if let Some(v) = std::env::var_os(var) {
                roots.push(PathBuf::from(v));
            }
        }
        if let Some(h) = std::env::var_os("HOME") {
            roots.push(PathBuf::from(&h).join(".local/share"));
            roots.push(PathBuf::from(&h).join(".config"));
        }
        // Flatpak installs
        if let Some(h) = std::env::var_os("HOME") {
            for app in ["dev.eden_emu.eden", "org.yuzu_emu.yuzu", "io.github.ryubing.Ryujinx", "org.ryujinx.Ryujinx"] {
                roots.push(PathBuf::from(&h).join(".var/app").join(app).join("data"));
            }
        }
        let names: &[&str] = match kind {
            Kind::YuzuFamily => &["eglantine", "lichii", "fritchii", "orchid", "guarana", "eden", "yuzu", "suyu", "sudachi", "citron", "torzu"],
            Kind::Ryujinx => &["Ryujinx"],
            Kind::ObeliskChamber | Kind::FefwRecomp | Kind::EmblemWeave => &[],
        };
        let mut out = Vec::new();
        // a portable yuzu-family install (a "user" folder beside the emulator) when Fateloom sits beside it
        let mut bases: Vec<PathBuf> = Vec::new();
        if kind == Kind::YuzuFamily {
            if let Some(d) = std::env::current_exe().ok().and_then(|e| e.parent().map(Path::to_path_buf)) {
                bases.push(d.join("user").join("load"));
            }
        }
        for r in &roots {
            for n in names {
                bases.push(match kind {
                    Kind::Ryujinx => r.join(n).join("mods").join("contents"),
                    _ => r.join(n).join("load"),
                });
            }
        }
        for base in &bases {
            let Ok(rd) = fs::read_dir(base) else { continue };
            for t in rd.flatten() {
                let td = t.path();
                let has_tables = code::find_mods(&td).iter().any(|(_, d)| d.join("romfs").join("GameData").is_dir());
                if has_tables && !out.contains(&td) {
                    out.push(td);
                }
            }
        }
        out
    }

    pub fn dump(&self) -> Dump {
        let patch = (!self.romfs_patch.trim().is_empty()).then(|| PathBuf::from(self.romfs_patch.trim()));
        Dump::new(Path::new(self.romfs.trim()), patch.as_deref())
    }

    pub fn mods_root(&self) -> PathBuf {
        PathBuf::from(self.mods.trim())
    }

    /// Where code mods' edits are captured: beside the mods folder, never inside it.
    pub fn capture_dir(&self) -> PathBuf {
        self.mods_root().parent().unwrap_or(Path::new(".")).join("mod_edits_capture")
    }

    pub fn check(&self) -> Result<(), String> {
        if self.mods.trim().is_empty() || !self.mods_root().is_dir() {
            return Err("Choose your mods folder first.".into());
        }
        let title = self.mods_root().file_name().is_some_and(|n| n.len() == 16 && n.to_string_lossy().bytes().all(|c| c.is_ascii_hexdigit()));
        if self.kind() == Kind::YuzuFamily && !title {
            return Err("Choose the game's own folder inside the emulator's mods folder: the one named by its 16-character title id.".into());
        }
        if self.romfs.trim().is_empty() || !Path::new(self.romfs.trim()).is_dir() {
            return Err("Choose the game's romfs folder (from your dump) first.".into());
        }
        Ok(())
    }
}

/// One installed mod as the window lists it.
#[derive(Clone, Debug)]
pub struct ModLine {
    pub name: String,
    pub romfs_on: bool,
    pub exefs_on: bool,
    pub has_romfs: bool,
    pub dlls: Vec<String>,
    pub hooks: usize,
    pub merged_mod: bool,
}

/// A pick the player made in the window: (file, row name, row number, the mod merged in at that step) -> pick.
pub type Picks = HashMap<(String, String, usize, String), Pick>;

pub struct ScanResult {
    pub mods: Vec<ModLine>,
    pub tables: FolderReport,
    pub code_scan: code::Scan,
    pub code: code::Report,
    pub built_in_checked: bool,
    /// None: no merged mod. Some(None): up to date. Some(Some(why)): out of date.
    pub merged: Option<Option<String>>,
    pub saved_picks: Vec<SavedPick>,
    /// Code mods' edits from an earlier capture (used in the preview when present).
    pub capture_used: bool,
    /// What was read of the emulator's own mod switches.
    pub host_note: String,
    /// Mods whose names sort ahead of the merged mod: their copies of a merged file would beat it.
    pub ahead: Vec<String>,
}

fn pick_fn<'a>(picks: &'a Picks, saved: &'a [SavedPick]) -> impl Fn(&str, &str, usize, &str) -> Option<Pick> + 'a {
    move |path: &str, row: &str, x: usize, incoming: &str| {
        picks
            .iter()
            .find(|((p, r, i, m), _)| p.eq_ignore_ascii_case(path) && r == row && *i == x && m == incoming)
            .map(|(_, w)| *w)
            .or_else(|| saved.iter().rev().find(|p| p.fits(path, row, x, incoming)).map(|p| p.pick))
    }
}

fn capture_ready(s: &Settings) -> Option<PathBuf> {
    let c = s.capture_dir();
    c.join(folder::DLL_EDITS).is_file().then_some(c)
}

pub fn scan(s: &Settings, picks: &Picks) -> Result<ScanResult, String> {
    s.check()?;
    let host_note = s.apply_host();
    let root = s.mods_root();
    let out = s.out_name();
    let saved = folder::read_picks(&root.join(out));
    let cap = if s.kind() == Kind::ObeliskChamber { capture_ready(s) } else { None };
    let tables = folder::merge_folder(&s.dump(), &root, out, !s.last_wins(), false, cap.as_deref(), &pick_fn(picks, &saved))?;
    let code_scan = code::scan(&root);
    let ours = if s.kind() == Kind::ObeliskChamber { build_of_mods(&code_scan).map(|b| built_in_sites(&b)).unwrap_or_default() } else { Vec::new() };
    let code = code::report(&code_scan, build_of_mods(&code_scan).as_deref(), &Default::default(), &ours);
    let mut mods = Vec::new();
    for (name, d) in code::find_mods(&root) {
        let dlls = code_scan.dlls.iter().filter(|(m, _)| *m == name).map(|(_, f)| f.clone()).collect();
        let hooks = code.code_mods.iter().find(|m| m.name == name).map(|m| m.hooks.len()).unwrap_or(0);
        mods.push(ModLine {
            romfs_on: folder::part_on(&d, "romfs"),
            exefs_on: folder::part_on(&d, "exefs"),
            has_romfs: d.join("romfs").is_dir(),
            merged_mod: d.join(MARKER).is_file(),
            name,
            dlls,
            hooks,
        });
    }
    // mods that would beat the merged mod: sorting ahead of it (first wins) or after it (last wins)
    let beats = if s.last_wins() { std::cmp::Ordering::Greater } else { std::cmp::Ordering::Less };
    let ahead: Vec<String> = mods.iter().filter(|m| !m.merged_mod && m.romfs_on && m.has_romfs && host::order(if host::fefw_family() { &m.name } else { m.name.rsplit('/').next().unwrap_or(&m.name) }, out) == beats).map(|m| m.name.clone()).collect();
    let merged = root.join(out).join(MARKER).is_file().then(|| folder::changed_since_merge(&s.dump(), &root, out));
    Ok(ScanResult { mods, tables, code_scan, code, built_in_checked: !ours.is_empty(), merged, saved_picks: saved, capture_used: cap.is_some(), host_note, ahead })
}

pub struct MergeResult {
    pub report: FolderReport,
    pub captured: bool,
    pub capture_error: Option<String>,
}

/// Captures code mods' table edits first when the game's exe is set and a code mod wants its tables merged, then writes the
/// merged mod.
pub fn merge(s: &Settings, picks: &Picks) -> Result<MergeResult, String> {
    s.check()?;
    s.apply_host();
    let root = s.mods_root();
    let out = s.out_name();
    folder::adopt_other_name(&root, out)?;
    let saved = folder::read_picks(&root.join(out));
    let code_wanted = code::find_mods(&root).iter().any(|(n, d)| {
        n != out && folder::part_on(d, "exefs") && folder::merge_tables_on(d) && fs::read_dir(d.join("exefs")).map(|rd| rd.flatten().any(|e| e.path().extension().is_some_and(|x| x.eq_ignore_ascii_case("dll")))).unwrap_or(false)
    });
    let (mut captured, mut capture_error) = (false, None);
    if code_wanted && s.kind() == Kind::ObeliskChamber && !s.exe.trim().is_empty() {
        let exe = PathBuf::from(s.exe.trim());
        let run_dir = exe.parent().map(Path::to_path_buf).unwrap_or_else(|| PathBuf::from("."));
        match folder::capture(&exe, &run_dir, &s.capture_dir()) {
            Ok(()) => captured = true,
            Err(e) => capture_error = Some(e),
        }
    }
    let cap = if captured { Some(s.capture_dir()) } else { None };
    let report = folder::merge_folder(&s.dump(), &root, out, !s.last_wins(), true, cap.as_deref(), &pick_fn(picks, &saved))?;
    Ok(MergeResult { report, captured, capture_error })
}

/// Deletes the merged mod, only when it carries Fateloom's marker. Your own mods are never touched.
pub fn remove(s: &Settings) -> Result<String, String> {
    let dir = s.mods_root().join(s.out_name());
    if !dir.join(MARKER).is_file() {
        return Err(format!("{} is not a merged mod made by Fateloom; nothing removed", dir.display()));
    }
    fs::remove_dir_all(&dir).map_err(|e| format!("{}: {e}", dir.display()))?;
    Ok(format!("Removed {}", dir.display()))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn game_ini_fills_the_folders() {
        let dir = std::env::temp_dir().join(format!("fateloom_ini_{}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        fs::create_dir_all(&dir).unwrap();
        fs::write(dir.join("ObeliskChamber.ini"), "\u{feff}[gfx]\nmods = no\n[fs]\nromfs = C:/dump/romfs ; base\nmod_priority = last\n").unwrap();
        let mut s = Settings::default();
        s.from_game_ini(&dir.join("ObeliskChamber.ini")).unwrap();
        assert_eq!(PathBuf::from(&s.mods), dir.join("mods"));
        assert!(s.romfs.ends_with("romfs") && s.last_wins && s.romfs_patch.is_empty());
        assert_eq!(s.out_name(), "zz-Merged");
        let _ = fs::remove_dir_all(&dir);
    }
}
