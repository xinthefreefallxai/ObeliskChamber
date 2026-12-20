//! Code conflicts between installed mods: patches that write the same bytes, hook sites two mods add, a patch over another mod's
//! site, and (given the game's function list) two mods changing or hooking the same function.
//!
//! This reads the mods folder only, before any Set up, so the launcher can show it as soon as mods are installed. Set up's own
//! record (game-build/release/fefw_build.py, ObeliskChamber_setup_conflicts.json) stays the word on what was built; the rules
//! here follow it: mod folders as find_mod_dirs finds them, name order ignoring case (the later mod's bytes win), `.ips` /
//! `.ips32` named by build ID, `.pchtxt` read as Eden's IPSwitchCompiler reads it unless the mod's mod.ini says
//! `patch_rules = recomp`, `.sites` lines `<kind> <guest address>` under `@nsobid <id>`.
//! Patch offsets count from the start of the uncompressed code file with its 0x100-byte header, as on Atmosphere and Eden, so
//! main's guest address is 0x7100000000 + offset - 0x100.

use std::collections::{BTreeMap, BTreeSet};
use std::fs;
use std::path::{Path, PathBuf};

pub const MAIN_BASE: u64 = 0x71_0000_0000;
const NSO_HEADER: u64 = 0x100;

/// One mod's patch file and the byte ranges it writes: (file offset, length).
#[derive(Debug, Clone)]
pub struct PatchFile {
    pub mod_name: String,
    pub file: String,
    /// Build ID it is for, lower-case hex padded with zeros to 64 digits.
    pub build: String,
    pub ranges: Vec<(u64, u64)>,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Site {
    pub mod_name: String,
    pub at: String,
    pub kind: String,
    pub build: String,
    pub addr: u64,
    /// What the mod's author says the site is for: the comment on its line, or the comment lines just above it.
    pub note: String,
}

/// What a site of this kind lets a hook do, in plain words.
pub fn kind_words(kind: &str) -> &'static str {
    match kind {
        "inline" => "runs the mod's code before this instruction; the game's code always carries on",
        "midhook" => "runs the mod's code before this instruction and may end the game's function early",
        "entryhook" => "runs when the game's function starts and may replace the whole function",
        _ => "unknown kind",
    }
}

/// The lines of a `.sites` file: (build ID, [(line number, kind, address, note)]). A note is the comment on the line, else the
/// comment lines just above it; sites that follow one another share the comment above the first (as in our own main.sites).
pub fn parse_sites(text: &str) -> (Option<String>, Vec<(usize, String, u64, String)>) {
    let (mut build, mut recs) = (None, Vec::new());
    let (mut above, mut fresh) = (String::new(), true);
    for (ln, line) in text.trim_start_matches('\u{feff}').lines().enumerate() {
        let (code, comment) = match line.split_once('#') {
            Some((c, n)) => (c, n.trim()),
            None => (line, ""),
        };
        let w: Vec<&str> = code.split_whitespace().collect();
        match w.as_slice() {
            [] => {
                if comment.is_empty() {
                    above.clear();
                } else {
                    // a comment after a site starts a new block
                    if !fresh {
                        above.clear();
                    }
                    if !above.is_empty() {
                        above.push(' ');
                    }
                    above += comment;
                }
                fresh = true;
            }
            [k, id] if k.eq_ignore_ascii_case("@nsobid") => build = norm_build(id),
            [kind @ ("inline" | "midhook" | "entryhook"), a] => {
                if let Ok(addr) = u64::from_str_radix(a.trim_start_matches("0x").trim_start_matches("0X"), 16) {
                    recs.push((ln + 1, kind.to_string(), addr, if comment.is_empty() { above.clone() } else { comment.to_string() }));
                }
                fresh = false;
            }
            _ => fresh = false,
        }
    }
    (build, recs)
}

/// The optional `hooks.txt` in a mod's folder (beside mod.ini): what the mod's code does, in the mod maker's words, for the code
/// report. The standard format, one item per line, `#` starts a comment:
///
/// ```text
/// about = <one line on what the mod's code does>
/// @nsobid <build ID of main>          the lines below are for that game version; lines above any @nsobid are for every version
/// 0x<hex address> = <what the hook there does>
/// ```
///
/// An address is one the mod hooks: a site of its own `.sites` file, or a place Obelisk Chamber or another mod provides (which
/// no file of the mod names otherwise). Returns (about, [(build or None, address, text)]).
pub fn parse_hooks_txt(text: &str) -> (String, Vec<(Option<String>, u64, String)>) {
    let (mut about, mut recs, mut build) = (String::new(), Vec::new(), None);
    for line in text.trim_start_matches('\u{feff}').lines() {
        // a comment is a whole line: a '#' inside a description is part of it
        let line = line.trim();
        if line.starts_with('#') {
            continue;
        }
        // "@nsobid <id>" as in a .sites file; "@nsobid-<id>" (the pchtxt spelling) is taken too
        if line.len() >= 7 && line[..7].eq_ignore_ascii_case("@nsobid") {
            build = norm_build(line[7..].trim_start_matches('-').split_whitespace().next().unwrap_or(""));
            continue;
        }
        let Some((k, v)) = line.split_once('=') else { continue };
        let (k, v) = (k.trim(), v.trim());
        if k.eq_ignore_ascii_case("about") {
            about = v.to_string();
        } else if let Some(Ok(addr)) = k.strip_prefix("0x").or(k.strip_prefix("0X")).map(|h| u64::from_str_radix(h, 16)) {
            if !v.is_empty() {
                recs.push((build.clone(), addr, v.to_string()));
            }
        }
    }
    (about, recs)
}

/// Obelisk Chamber's own hook sites for a build of main (address, kind, what it is for), from the lists in
/// recomp/games/fefw/builds/<build ID>/main.sites, which are built into the tool so it works on its own. Empty for a build we
/// have no list for.
pub fn built_in_sites(build: &str) -> Vec<(u64, String, String)> {
    const LISTS: [(&str, &str); 2] = [
        ("DB93B0125F4850601D61C3EDDE012F8EB2ECFE77", include_str!("../../../recomp/games/fefw/builds/DB93B0125F4850601D61C3EDDE012F8EB2ECFE77/main.sites")),
        ("BDE67CF40E0FE77113188F3AA9D01DD545C6B536", include_str!("../../../recomp/games/fefw/builds/BDE67CF40E0FE77113188F3AA9D01DD545C6B536/main.sites")),
    ];
    let want = norm_build(build);
    LISTS
        .iter()
        .find(|(id, _)| norm_build(id) == want)
        .map(|(_, text)| parse_sites(text).1.into_iter().map(|(_, kind, a, note)| (a, kind, built_in_name(&note))).collect())
        .unwrap_or_default()
}

/// What a built-in site is for, in a few words for players: our lists' comments start each site's block with a short name
/// before "(runtime <file>...)" and go on with notes for developers. A list's heading can run into the first block, so the
/// name is what stands between the last sentence or bracket end and that "(runtime".
fn built_in_name(note: &str) -> String {
    let head = note.split("(runtime").next().unwrap_or(note);
    let head = head.trim_end();
    let start = [") ", ". ", ": "].iter().filter_map(|sep| head.rfind(sep).map(|i| i + sep.len())).max().unwrap_or(0);
    let name = head[start..].trim();
    if name.is_empty() { "a built-in hook".to_string() } else { name.to_string() }
}

/// The build of main the installed mods' hook files are for, when they all name one.
pub fn build_of_mods(s: &Scan) -> Option<String> {
    let mut builds: BTreeSet<&str> = s.sites.iter().map(|st| st.build.as_str()).collect();
    builds.extend(s.described.iter().filter_map(|d| d.build.as_deref()));
    if builds.len() == 1 { builds.into_iter().next().map(str::to_string) } else { None }
}

/// A hook a mod's hooks.txt describes.
#[derive(Debug, Clone)]
pub struct Described {
    pub mod_name: String,
    pub build: Option<String>,
    pub addr: u64,
    pub text: String,
}

#[derive(Debug, Default)]
pub struct Scan {
    /// (mod, text) from each hooks.txt `about` line.
    pub about: Vec<(String, String)>,
    pub described: Vec<Described>,
    pub mods: Vec<String>,
    /// (mod, DLL file) for every code mod DLL directly in an exefs/.
    pub dlls: Vec<(String, String)>,
    /// Mods whose mod.ini says `merge_tables = off` (their table edits stay out of the merged mod).
    pub tables_live: Vec<String>,
    pub patches: Vec<PatchFile>,
    pub sites: Vec<Site>,
    /// Files that could not be read, with why.
    pub problems: Vec<String>,
}

pub fn norm_build(text: &str) -> Option<String> {
    let t = text.trim().to_ascii_lowercase();
    if t.len() < 16 || t.len() > 64 || !t.bytes().all(|c| c.is_ascii_hexdigit()) {
        return None;
    }
    Some(format!("{t:0<64}"))
}

/// The mods below `root` as the runtime finds them: a folder with romfs/, romfslite/, romfs_ext/ or exefs/ is a mod; names
/// starting with -, _ or . are off; up to four levels down (title ID folders). Sorted by name ignoring case.
pub fn find_mods(root: &Path) -> Vec<(String, PathBuf)> {
    fn walk(d: &Path, name: &str, depth: u32, out: &mut Vec<(String, PathBuf)>) {
        if depth > 0 && ["romfs", "romfslite", "romfs_ext", "exefs"].iter().any(|k| d.join(k).is_dir()) {
            out.push((name.to_string(), d.to_path_buf()));
            return;
        }
        if depth >= crate::host::mod_depth() {
            return;
        }
        let Ok(rd) = fs::read_dir(d) else { return };
        let mut subs: Vec<_> = rd.flatten().filter(|e| e.path().is_dir()).map(|e| e.file_name().to_string_lossy().into_owned()).collect();
        subs.sort();
        for s in subs {
            if s.is_empty() || (crate::host::skips_prefixed() && "-_.".contains(s.chars().next().unwrap())) {
                continue;
            }
            let n = if name.is_empty() { s.clone() } else { format!("{name}/{s}") };
            walk(&d.join(&s), &n, depth + 1, out);
        }
    }
    let mut out = Vec::new();
    walk(root, "", 0, &mut out);
    // the host's load order (name bytes; Ryujinx ignoring case)
    out.sort_by(|a, b| crate::host::order(&a.0, &b.0));
    out
}

fn mod_rules_recomp(d: &Path) -> bool {
    if crate::host::recomp_patch_rules() {
        return true;
    }
    if !crate::host::reads_mod_ini() {
        return false;
    }
    let Ok(t) = fs::read_to_string(d.join("mod.ini")) else { return false };
    t.lines().any(|l| {
        let l = l.split(['#', ';']).next().unwrap_or("");
        let mut kv = l.splitn(2, '=');
        kv.next().map(|k| k.trim().eq_ignore_ascii_case("patch_rules")).unwrap_or(false)
            && kv.next().map(|v| v.trim().eq_ignore_ascii_case("recomp")).unwrap_or(false)
    })
}

/// A `.pchtxt` as fefw-recomp's Set up reads it (game-build/release/fefw_build.py `parse_pchtxt`): `//` comments, lines off
/// until `@enabled`, a patch line is exactly 8 hex digits then a value, `offset_shift` is a Python `int(x, 0)` (256 is decimal).
fn parse_pchtxt_fefw(text: &str) -> (Option<String>, Vec<(u64, u64)>) {
    let mut out = Vec::new();
    let (mut shift, mut enabled, mut bid) = (0i64, false, None::<String>);
    for raw in text.lines() {
        let line = raw.split("//").next().unwrap_or("").trim();
        if line.is_empty() {
            continue;
        }
        let low = line.to_ascii_lowercase();
        if let Some(id) = low.strip_prefix("@nsobid-") {
            bid.get_or_insert_with(|| id.trim().to_string());
            continue;
        }
        match low.as_str() {
            "@stop" => break,
            "@enabled" => {
                enabled = true;
                continue;
            }
            "@disabled" => {
                enabled = false;
                continue;
            }
            _ => {}
        }
        if low.starts_with("@flag") {
            let parts: Vec<&str> = line.split_whitespace().collect();
            if parts.len() >= 3 && parts[1].eq_ignore_ascii_case("offset_shift") {
                if let Some(v) = python_int0(parts[2]) {
                    shift = v;
                }
            }
            continue;
        }
        if low.starts_with('@') {
            continue;
        }
        let b = line.as_bytes();
        if b.len() < 10 || !b[..8].iter().all(u8::is_ascii_hexdigit) || !b[8].is_ascii_whitespace() {
            continue;
        }
        if !enabled {
            continue;
        }
        let val = line[8..].trim();
        let len = if let Some(st) = val.strip_prefix('"') {
            match st.strip_suffix('"') {
                Some(body) => unescape_len(body),
                None => continue,
            }
        } else {
            let hx: String = val.chars().filter(|c| !c.is_whitespace()).collect();
            if hx.len() % 2 != 0 || !hx.bytes().all(|c| c.is_ascii_hexdigit()) {
                continue;
            }
            (hx.len() / 2) as u64
        };
        let Ok(a) = u64::from_str_radix(&line[..8], 16) else { continue };
        out.push(((a as i64 + shift) as u64, len));
    }
    (bid, out)
}

/// Python's `int(x, 0)`: 0x/0o/0b prefixes, a leading sign, `_` between digits; a decimal with a leading 0 is refused.
fn python_int0(v: &str) -> Option<i64> {
    let (neg, body) = match v.strip_prefix('-') {
        Some(b) => (true, b),
        None => (false, v.strip_prefix('+').unwrap_or(v)),
    };
    let body = body.replace('_', "");
    let low = body.to_ascii_lowercase();
    let n = if let Some(h) = low.strip_prefix("0x") {
        i64::from_str_radix(h, 16).ok()?
    } else if let Some(o) = low.strip_prefix("0o") {
        i64::from_str_radix(o, 8).ok()?
    } else if let Some(b) = low.strip_prefix("0b") {
        i64::from_str_radix(b, 2).ok()?
    } else if low.len() > 1 && low.starts_with('0') && low.bytes().any(|c| c != b'0') {
        return None;
    } else {
        low.parse::<i64>().ok()?
    };
    Some(if neg { -n } else { n })
}

/// Bytes of a string value after Python's `unicode_escape` decode then latin-1 encode (one byte per escape or character).
fn unescape_len(body: &str) -> u64 {
    let mut n = 0u64;
    let mut it = body.chars().peekable();
    while let Some(c) = it.next() {
        if c == '\\' {
            match it.next() {
                Some('x') => {
                    it.next();
                    it.next();
                }
                Some(d) if d.is_digit(8) => {
                    for _ in 0..2 {
                        if it.peek().is_some_and(|c| c.is_digit(8)) {
                            it.next();
                        }
                    }
                }
                _ => {}
            }
        }
        n += 1;
    }
    n
}

/// IPS (PATCH..EOF) or IPS32 (IPS32..EEOF) records as (offset, length).
pub fn parse_ips(b: &[u8]) -> Result<Vec<(u64, u64)>, String> {
    let (osz, end, mut p) = if b.starts_with(b"IPS32") {
        (4usize, &b"EEOF"[..], 5usize)
    } else if b.starts_with(b"PATCH") {
        (3, &b"EOF"[..], 5)
    } else {
        return Err("not an IPS patch (no PATCH or IPS32 header)".into());
    };
    let mut out = Vec::new();
    loop {
        if b.get(p..p + end.len()) == Some(end) && p + end.len() + 3 >= b.len() {
            return Ok(out);
        }
        if p + osz + 2 > b.len() {
            return Err(format!("ends without {}", String::from_utf8_lossy(end)));
        }
        let off = b[p..p + osz].iter().fold(0u64, |a, &c| a << 8 | c as u64);
        let size = u16::from_be_bytes([b[p + osz], b[p + osz + 1]]) as u64;
        p += osz + 2;
        if size == 0 {
            if p + 3 > b.len() {
                return Err("an RLE record is cut short".into());
            }
            out.push((off, u16::from_be_bytes([b[p], b[p + 1]]) as u64));
            p += 3;
        } else {
            if p + size as usize > b.len() {
                return Err(format!("a record at 0x{off:x} is cut short"));
            }
            out.push((off, size));
            p += size as usize;
        }
    }
}

fn strip_comment(raw: &str, emulator: bool) -> &str {
    let b = raw.as_bytes();
    let mut q: Option<u8> = None;
    let mut i = 0;
    while i < b.len() {
        let c = b[i];
        if c == b'\\' && q.is_some() {
            i += 2;
            continue;
        }
        if c == b'"' || (emulator && c == b'\'') {
            q = if q == Some(c) { None } else { q.or(Some(c)) };
        } else if q.is_none() && c == b'/' && (emulator || b.get(i + 1) == Some(&b'/')) {
            return raw[..i].trim();
        } else if q.is_none() && emulator && c == b'#' && i > 0 {
            return raw[..i].trim();
        }
        i += 1;
    }
    raw.trim()
}

/// C strtoll(text, 0, 0): Eden's offset_shift.
fn c_strtoll(text: &str) -> i64 {
    let mut t = text.trim_start();
    let mut sign = 1i128;
    if let Some(r) = t.strip_prefix('-') {
        sign = -1;
        t = r;
    } else if let Some(r) = t.strip_prefix('+') {
        t = r;
    }
    let (base, rest) = if (t.starts_with("0x") || t.starts_with("0X")) && t[2..].chars().next().is_some_and(|c| c.is_ascii_hexdigit()) {
        (16, &t[2..])
    } else if t.starts_with('0') {
        (8, t)
    } else {
        (10, t)
    };
    let mut n: i128 = 0;
    for c in rest.chars() {
        let Some(d) = c.to_digit(base) else { break };
        n = (n * base as i128 + d as i128).min(1 << 64);
    }
    (sign * n).clamp(i64::MIN as i128, i64::MAX as i128) as i64
}

/// Byte length a pchtxt value writes, or None when it is neither "a string" nor hex bytes.
fn value_len(val: &str, emulator: bool) -> Option<u64> {
    let first = val.as_bytes()[0];
    if first == b'"' || (emulator && first == b'\'') {
        if val.len() < 2 || !val.ends_with(first as char) {
            return None;
        }
        let body = &val.as_bytes()[1..val.len() - 1];
        let mut n = 0u64;
        let mut i = 0;
        while i < body.len() {
            i += if body[i] == b'\\' && i + 1 < body.len() { 2 } else { 1 };
            n += 1;
        }
        return Some(n);
    }
    let hx: String = if emulator { val.split_whitespace().last()?.to_string() } else { val.split_whitespace().collect() };
    if hx.is_empty() || hx.len() % 2 != 0 || !hx.bytes().all(|c| c.is_ascii_hexdigit()) {
        return None;
    }
    Some(hx.len() as u64 / 2)
}

/// A .pchtxt file's build ID (the last @nsobid- line on Eden's rules, the first otherwise) and the ranges it writes.
pub fn parse_pchtxt(text: &str, emulator: bool) -> (Option<String>, Vec<(u64, u64)>) {
    if !emulator && crate::host::fefw_patch_rules() {
        return parse_pchtxt_fefw(text);
    }
    let mut out = Vec::new();
    let mut shift: i64 = 0;
    let mut enabled = if emulator { None } else { Some(true) };
    let mut bid: Option<String> = None;
    for raw in text.lines() {
        let line = strip_comment(raw, emulator);
        if line.is_empty() || line.starts_with(';') || line.starts_with('#') {
            continue;
        }
        let low = line.to_ascii_lowercase();
        if let Some(id) = low.strip_prefix("@nsobid-") {
            if emulator || bid.is_none() {
                bid = Some(id.trim().to_string());
            }
            continue;
        }
        match low.as_str() {
            "@stop" => break,
            "@enabled" => {
                enabled = Some(true);
                continue;
            }
            "@disabled" => {
                enabled = Some(false);
                continue;
            }
            _ => {}
        }
        if low.starts_with("@flag") {
            let parts: Vec<&str> = line.split_whitespace().collect();
            if parts.len() >= 3 && parts[1].eq_ignore_ascii_case("offset_shift") {
                shift = if emulator {
                    c_strtoll(parts[2])
                } else {
                    let v = parts[2];
                    let (neg, body) = v.strip_prefix('-').map(|b| (true, b)).unwrap_or((false, v));
                    let body = body.strip_prefix("0x").or(body.strip_prefix("0X")).unwrap_or(body);
                    i64::from_str_radix(body, 16).map(|n| if neg { -n } else { n }).unwrap_or(shift)
                };
            }
            continue;
        }
        if low.starts_with('@') {
            continue;
        }
        let body = line.strip_prefix("0x").or(line.strip_prefix("0X")).unwrap_or(line);
        let digits = body.bytes().take_while(|c| c.is_ascii_hexdigit()).count();
        if digits == 0 || !body[digits..].starts_with(char::is_whitespace) {
            continue;
        }
        let val = body[digits..].trim();
        let Some(len) = value_len(val, emulator) else { continue };
        if enabled != Some(true) {
            continue;
        }
        let Ok(a) = u64::from_str_radix(&body[..digits], 16) else { continue };
        let addr = if emulator { ((a.min(0xFFFF_FFFF) as i64).wrapping_add(shift) as u64) & 0xFFFF_FFFF } else { (a as i64 + shift) as u64 };
        out.push((addr, len));
    }
    (bid, out)
}

fn files_below(d: &Path, out: &mut Vec<PathBuf>) {
    let Ok(rd) = fs::read_dir(d) else { return };
    let mut v: Vec<PathBuf> = rd.flatten().map(|e| e.path()).collect();
    v.sort_by_key(|p| p.file_name().map(|n| n.to_string_lossy().to_lowercase()));
    for p in v {
        if p.is_dir() {
            files_below(&p, out);
        } else {
            out.push(p);
        }
    }
}

/// Reads every mod's exefs patches and sites.
pub fn scan(mods_root: &Path) -> Scan {
    let mut s = Scan::default();
    for (name, d) in find_mods(mods_root) {
        s.mods.push(name.clone());
        if let Ok(t) = fs::read(d.join("hooks.txt")) {
            let (about, recs) = parse_hooks_txt(&String::from_utf8_lossy(&t));
            if !about.is_empty() {
                s.about.push((name.clone(), about));
            }
            // its addresses name hook places in ObeliskChamber's lifted code; an emulator has none
            s.described.extend(recs.into_iter().filter(|_| crate::host::loads_code_mods()).map(|(build, addr, text)| Described { mod_name: name.clone(), build, addr, text }));
        }
        let ex = d.join("exefs");
        if !ex.is_dir() || crate::host::is_off(&d) {
            continue;
        }
        if !crate::folder::merge_tables_on(&d) {
            s.tables_live.push(name.clone());
        }
        let emulator = !mod_rules_recomp(&d);
        let mut files = Vec::new();
        files_below(&ex, &mut files);
        for f in files {
            let rel = f.strip_prefix(&d).unwrap_or(&f).to_string_lossy().replace('\\', "/");
            let where_ = format!("{name}/{rel}");
            let fname = f.file_name().unwrap_or_default().to_string_lossy().into_owned();
            let lower = fname.to_lowercase();
            let stem = fname.split('.').next().unwrap_or("");
            if lower.ends_with(".ips") || lower.ends_with(".ips32") {
                let Some(build) = norm_build(stem) else {
                    s.problems.push(format!("{where_}: the name is not a build ID"));
                    continue;
                };
                match fs::read(&f).map_err(|e| e.to_string()).and_then(|b| parse_ips(&b)) {
                    Ok(ranges) => s.patches.push(PatchFile { mod_name: name.clone(), file: where_, build, ranges }),
                    Err(e) => s.problems.push(format!("{where_}: {e}")),
                }
            } else if lower.ends_with(".pchtxt") {
                let Ok(t) = fs::read(&f) else {
                    s.problems.push(format!("{where_}: cannot be read"));
                    continue;
                };
                let (bid, ranges) = parse_pchtxt(&String::from_utf8_lossy(&t), emulator);
                match bid.as_deref().and_then(norm_build) {
                    Some(build) => s.patches.push(PatchFile { mod_name: name.clone(), file: where_, build, ranges }),
                    None => s.problems.push(format!("{where_}: no usable @nsobid- line")),
                }
            } else if !crate::host::loads_code_mods() {
                // .sites hooks and DLL code mods are the recomps'; an emulator loads neither
                continue;
            } else if lower.ends_with(".sites") && f.parent() == Some(ex.as_path()) {
                let Ok(t) = fs::read(&f) else { continue };
                let (build, recs) = parse_sites(&String::from_utf8_lossy(&t));
                match build {
                    Some(b) => s.sites.extend(recs.into_iter().map(|(ln, kind, addr, note)| Site { mod_name: name.clone(), at: format!("{where_}:{ln}"), kind, build: b.clone(), addr, note })),
                    None => s.problems.push(format!("{where_}: no @nsobid line")),
                }
            } else if lower.ends_with(".dll") && f.parent() == Some(ex.as_path()) {
                s.dlls.push((name.clone(), fname.clone()));
            }
        }
    }
    s
}

/// Two mods writing the same bytes of one code file.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ByteClash {
    pub build: String,
    /// The mod applied first and the one applied later (whose bytes win), with their files.
    pub first: (String, String),
    pub later: (String, String),
    /// First clashing offset and how many bytes clash in all.
    pub at: u64,
    pub bytes: u64,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct SharedSite {
    pub addr: u64,
    /// (mod, kind, file:line) for each mod that adds it, in load order.
    pub by: Vec<(String, String, String)>,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct PatchOverSite {
    pub addr: u64,
    pub site: (String, String),
    pub patch: (String, String),
}

/// A game function two or more mods change (patch bytes in it) or hook (a site in it).
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct SharedFunction {
    pub start: u64,
    /// (mod, "patch" | site kind, file) per mod and way, in load order.
    pub by: Vec<(String, String, String)>,
}

#[derive(Debug, Default)]
pub struct Report {
    pub byte_clashes: Vec<ByteClash>,
    pub shared_sites: Vec<SharedSite>,
    pub patches_over_sites: Vec<PatchOverSite>,
    pub shared_functions: Vec<SharedFunction>,
    /// Every mod with code, in load order, with what its code does as far as its files say.
    pub code_mods: Vec<CodeMod>,
}

/// One hook site of a mod, described.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct HookInfo {
    pub addr: u64,
    pub kind: String,
    /// The game function the site is in, when the function list was given.
    pub function: Option<u64>,
    /// What the hook does in the mod maker's words: the mod's hooks.txt line for the address, else the comment in its .sites file
    /// ("" when neither says).
    pub note: String,
    /// Whose place it is: "own" (the mod's .sites), "built-in" (one of Obelisk Chamber's sites), "another mod's" (a site another
    /// mod adds), "unknown" (hooks.txt names an address that is no site we know: the hook would never run), or "not checked"
    /// (no list of Obelisk Chamber's sites for this game version was at hand).
    pub place: String,
    /// One of Obelisk Chamber's own sites in the same function (address and what it is for), when `ours` was given.
    pub ours_in_function: Option<(u64, String)>,
    pub at: String,
}

#[derive(Debug, Clone, PartialEq, Eq, Default)]
pub struct CodeMod {
    pub name: String,
    pub dlls: Vec<String>,
    pub patch_files: usize,
    pub hooks: Vec<HookInfo>,
    /// hooks.txt `about`.
    pub about: String,
    /// `merge_tables = off` in its mod.ini.
    pub tables_live: bool,
}

/// Function starts from a list: hex addresses, or any `f_<hex>` names (the lifter's funcs.h), one or more per line.
pub fn read_function_starts(text: &str) -> BTreeSet<u64> {
    let mut out = BTreeSet::new();
    for tok in text.split(|c: char| !(c.is_ascii_alphanumeric() || c == '_')) {
        let h = tok.strip_prefix("f_").or(tok.strip_prefix("0x")).unwrap_or(tok);
        if h.len() >= 8 && h.len() <= 16 && h.bytes().all(|c| c.is_ascii_hexdigit()) {
            if let Ok(v) = u64::from_str_radix(h, 16) {
                if v >= MAIN_BASE {
                    out.insert(v);
                }
            }
        }
    }
    out
}

/// `ours`: Obelisk Chamber's own sites for main's build (address, kind, what it is for), from `parse_sites` on its main.sites.
pub fn report(s: &Scan, main_build: Option<&str>, functions: &BTreeSet<u64>, ours: &[(u64, String, String)]) -> Report {
    let mut r = Report::default();
    let order: BTreeMap<&str, usize> = s.mods.iter().enumerate().map(|(i, m)| (m.as_str(), i)).collect();
    // byte clashes: every pair of records from different mods in one code file
    let mut by_build: BTreeMap<&str, Vec<(u64, u64, usize)>> = BTreeMap::new();
    for (pi, p) in s.patches.iter().enumerate() {
        for &(o, l) in &p.ranges {
            if l > 0 {
                by_build.entry(&p.build).or_default().push((o, o + l, pi));
            }
        }
    }
    let mut clash: BTreeMap<(String, usize, usize), (u64, u64)> = BTreeMap::new();
    for (b, recs) in by_build.iter_mut() {
        recs.sort();
        let mut open: Vec<(u64, u64, usize)> = Vec::new();
        for &(o, e, pi) in recs.iter() {
            open.retain(|&(_, oe, _)| oe > o);
            for &(oo, oe, opi) in &open {
                let (pa, pb) = (&s.patches[opi], &s.patches[pi]);
                if pa.mod_name == pb.mod_name {
                    continue;
                }
                let (f, l) = if order[pa.mod_name.as_str()] <= order[pb.mod_name.as_str()] { (opi, pi) } else { (pi, opi) };
                let ent = clash.entry((b.to_string(), f, l)).or_insert((u64::MAX, 0));
                ent.0 = ent.0.min(o.max(oo));
                ent.1 += e.min(oe) - o.max(oo);
            }
            open.push((o, e, pi));
        }
    }
    for ((build, f, l), (at, bytes)) in clash {
        let (pf, pl) = (&s.patches[f], &s.patches[l]);
        r.byte_clashes.push(ByteClash { build, first: (pf.mod_name.clone(), pf.file.clone()), later: (pl.mod_name.clone(), pl.file.clone()), at, bytes });
    }
    // sites: only those for main's build when it is known
    let main_ok = |b: &str| main_build.map_or(true, |m| m == b);
    let mut sites_at: BTreeMap<u64, Vec<&Site>> = BTreeMap::new();
    for st in s.sites.iter().filter(|st| main_ok(&st.build)) {
        sites_at.entry(st.addr).or_default().push(st);
    }
    // hooks a hooks.txt describes on a place that is not the mod's own (a built-in site, another mod's): the only way such a hook
    // shows before the game runs
    let described: Vec<&Described> = s.described.iter().filter(|d| d.build.as_deref().map_or(true, main_ok)).collect();
    let kind_at = |addr: u64| -> Option<(String, &'static str)> {
        ours.iter().find(|(a, _, _)| *a == addr).map(|(_, k, _)| (k.clone(), "built-in")).or_else(|| sites_at.get(&addr).map(|v| (v[0].kind.clone(), "another mod's")))
    };
    let mut hooked_at: BTreeMap<u64, Vec<(String, String, String)>> = BTreeMap::new();
    for (&addr, v) in &sites_at {
        hooked_at.insert(addr, v.iter().map(|st| (st.mod_name.clone(), st.kind.clone(), st.at.clone())).collect());
    }
    for d in &described {
        let own = sites_at.get(&d.addr).is_some_and(|v| v.iter().any(|st| st.mod_name == d.mod_name));
        if !own {
            let kind = kind_at(d.addr).map(|(k, _)| k).unwrap_or_else(|| "hook".into());
            hooked_at.entry(d.addr).or_default().push((d.mod_name.clone(), kind, format!("{}/hooks.txt", d.mod_name)));
        }
    }
    for (&addr, v) in &hooked_at {
        let mods: BTreeSet<&str> = v.iter().map(|(m, _, _)| m.as_str()).collect();
        if mods.len() > 1 {
            let mut by = v.clone();
            by.sort_by_key(|(m, _, _)| order.get(m.as_str()).copied().unwrap_or(usize::MAX));
            by.dedup_by(|a, b| a.0 == b.0);
            r.shared_sites.push(SharedSite { addr, by });
        }
    }
    // patches over another mod's site, and functions touched by several mods (main only: sites are in main)
    let site_builds: BTreeSet<&str> = s.sites.iter().map(|st| st.build.as_str()).collect();
    let mut fn_by: BTreeMap<u64, Vec<(String, String, String)>> = BTreeMap::new();
    let func_of = |a: u64| functions.range(..=a).next_back().copied();
    for p in &s.patches {
        let is_main = main_build.map_or(site_builds.contains(p.build.as_str()), |m| m == p.build);
        if !is_main {
            continue;
        }
        let mut seen = BTreeSet::new();
        for &(o, l) in &p.ranges {
            if o + l <= NSO_HEADER || l == 0 {
                continue;
            }
            let (ga, ge) = (MAIN_BASE + o.max(NSO_HEADER) - NSO_HEADER, MAIN_BASE + o + l - NSO_HEADER);
            for (&addr, v) in sites_at.range(ga.saturating_sub(3)..ge) {
                if addr + 4 > ga {
                    for st in v.iter().filter(|st| st.mod_name != p.mod_name) {
                        r.patches_over_sites.push(PatchOverSite { addr, site: (st.mod_name.clone(), st.at.clone()), patch: (p.mod_name.clone(), p.file.clone()) });
                    }
                }
            }
            if !functions.is_empty() {
                let mut f = func_of(ga);
                while let Some(fs) = f {
                    if fs >= ge || !seen.insert(fs) {
                        break;
                    }
                    fn_by.entry(fs).or_default().push((p.mod_name.clone(), "patch".into(), p.file.clone()));
                    f = functions.range(fs + 1..).next().copied();
                }
            }
        }
    }
    r.patches_over_sites.dedup();
    for m in &s.mods {
        let mut cm = CodeMod {
            name: m.clone(),
            dlls: s.dlls.iter().filter(|(n, _)| n == m).map(|(_, f)| f.clone()).collect(),
            patch_files: s.patches.iter().filter(|p| &p.mod_name == m).count(),
            tables_live: s.tables_live.contains(m),
            about: s.about.iter().find(|(n, _)| n == m).map(|(_, t)| t.clone()).unwrap_or_default(),
            ..Default::default()
        };
        let said = |addr: u64| described.iter().find(|d| &d.mod_name == m && d.addr == addr).map(|d| d.text.clone());
        let ours_near = |addr: u64, function: Option<u64>| ours.iter().find(|(a, _, _)| *a == addr || (function.is_some() && func_of(*a) == function)).map(|(a, _, n)| (*a, n.clone()));
        for st in s.sites.iter().filter(|st| &st.mod_name == m && main_ok(&st.build)) {
            let function = if functions.is_empty() { None } else { func_of(st.addr) };
            let note = said(st.addr).unwrap_or_else(|| st.note.clone());
            cm.hooks.push(HookInfo { addr: st.addr, kind: st.kind.clone(), function, note, place: "own".into(), ours_in_function: ours_near(st.addr, function), at: st.at.clone() });
        }
        for d in described.iter().filter(|d| &d.mod_name == m) {
            if cm.hooks.iter().any(|h| h.addr == d.addr) {
                continue;
            }
            let function = if functions.is_empty() { None } else { func_of(d.addr) };
            // without our own list for this game version nothing can be said about an address that is no mod's site
            let (kind, place) = kind_at(d.addr).unwrap_or_else(|| ("hook".into(), if ours.is_empty() { "not checked" } else { "unknown" }));
            cm.hooks.push(HookInfo { addr: d.addr, kind, function, note: d.text.clone(), place: place.into(), ours_in_function: ours_near(d.addr, function), at: format!("{m}/hooks.txt") });
        }
        if !cm.dlls.is_empty() || cm.patch_files > 0 || !cm.hooks.is_empty() || !cm.about.is_empty() {
            r.code_mods.push(cm);
        }
    }
    if !functions.is_empty() {
        for (&addr, v) in &sites_at {
            if let Some(fs) = func_of(addr) {
                for st in v {
                    fn_by.entry(fs).or_default().push((st.mod_name.clone(), st.kind.clone(), st.at.clone()));
                }
            }
        }
    }
    for (start, mut v) in fn_by {
        v.sort_by_key(|(m, _, _)| order.get(m.as_str()).copied().unwrap_or(usize::MAX));
        v.dedup_by(|a, b| a.0 == b.0 && a.1 == b.1);
        let mods: BTreeSet<&str> = v.iter().map(|(m, _, _)| m.as_str()).collect();
        if mods.len() > 1 {
            r.shared_functions.push(SharedFunction { start, by: v });
        }
    }
    r
}

#[cfg(test)]
mod tests {
    #[test]
    fn fefw_pchtxt_rules() {
        // off until @enabled, "Fade 00" is a title (not 8 digits), 256 is decimal, // comments
        let t = "@nsobid-ABCD\n@flag offset_shift 256\n00000010 AABB\nFade 00\n@enabled\nFade 00\n00000020 \"hi\\x00\" // two plus one\n00000030 11 22 33\n";
        let (bid, r) = parse_pchtxt_fefw(t);
        assert_eq!(bid.as_deref(), Some("abcd"));
        assert_eq!(r, vec![(0x20 + 256, 3), (0x30 + 256, 3)]);
        assert_eq!(python_int0("0x100"), Some(256));
        assert_eq!(python_int0("0100"), None);
        assert_eq!(python_int0("-16"), Some(-16));
    }

    use super::*;

    const BID: &str = "DB93B0125F4850601D61C3EDDE012F8EB2ECFE77";

    #[test]
    fn ips_and_ips32_records() {
        let mut b = b"PATCH".to_vec();
        b.extend_from_slice(&[0x00, 0x01, 0x00, 0x00, 0x04, 1, 2, 3, 4]);
        b.extend_from_slice(&[0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x10, 0xff]);
        b.extend_from_slice(b"EOF");
        assert_eq!(parse_ips(&b).unwrap(), vec![(0x100, 4), (0x200, 0x10)]);
        let mut b = b"IPS32".to_vec();
        b.extend_from_slice(&[0x01, 0x00, 0x00, 0x00, 0x00, 0x02, 9, 9]);
        b.extend_from_slice(b"EEOF");
        assert_eq!(parse_ips(&b).unwrap(), vec![(0x1000000, 2)]);
        assert!(parse_ips(b"PATCH\x00\x01").is_err());
    }

    #[test]
    fn pchtxt_blocks_shift_and_values() {
        let t = format!("@nsobid-{BID}\n@flag offset_shift 0x100\n00000010 AABB\n@enabled\n00000020 1F2003D5 // nop\n00000030 \"ab\"\n@disabled\n00000040 00\n");
        let (bid, r) = parse_pchtxt(&t, true);
        assert_eq!(bid, Some(BID.to_lowercase()));
        // Eden: nothing before the first block applies
        assert_eq!(r, vec![(0x120, 4), (0x130, 2)]);
        let (_, r) = parse_pchtxt(&t, false);
        assert_eq!(r, vec![(0x110, 2), (0x120, 4), (0x130, 2)]);
    }

    fn mods(dir: &Path, files: &[(&str, &[u8])]) {
        for (p, b) in files {
            let f = dir.join(p);
            fs::create_dir_all(f.parent().unwrap()).unwrap();
            fs::write(f, b).unwrap();
        }
    }

    #[test]
    fn report_finds_clashes_sites_and_functions() {
        let dir = std::env::temp_dir().join(format!("obmm_code_{}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        let p1 = format!("@nsobid-{BID}\n@enabled\n00001000 1F2003D51F2003D5\n");
        let p2 = format!("@nsobid-{BID}\n@enabled\n00001004 C0035FD6\n00002000 00\n00003112 0000\n");
        let s1 = format!("@nsobid {BID}\n# replaces the class check\n# (second line)\nentryhook 0x7100002000\nmidhook 0x7100003010 # skips the level cap\n");
        let s2 = format!("@nsobid {BID}\nentryhook 0x7100002000\n");
        let s3 = format!("@nsobid {BID}\nmidhook 0x7100003020\n");
        mods(&dir, &[
            ("A mod/exefs/a.pchtxt", p1.as_bytes()),
            ("B mod/exefs/b.pchtxt", p2.as_bytes()),
            ("A mod/exefs/a.sites", s1.as_bytes()),
            ("C mod/exefs/c.sites", s2.as_bytes()),
            ("D mod/exefs/d.sites", s3.as_bytes()),
            ("_off/exefs/x.sites", s2.as_bytes()),
            ("D mod/exefs/D.dll", b"MZ"),
            ("D mod/hooks.txt", b"about = Doubles arena rewards\n0x7100003004 = adds the reward on our frame update\n@nsobid 1111111111111111\n0x7100009999 = another version's hook\n"),
            ("C mod/hooks.txt", b"0x7100002000 = lets every class use staves\n0x7100003004 = counts frames\n0x7100008888 = nowhere\n"),
            ("D mod/mod.ini", b"merge_tables = off\n"),
        ]);
        let s = scan(&dir);
        assert_eq!(s.mods, vec!["A mod", "B mod", "C mod", "D mod"]);
        assert!(s.problems.is_empty(), "{:?}", s.problems);
        let funcs = read_function_starts("void f_7100000f00(Ctx*);\nvoid f_7100001f00(Ctx*);\nvoid f_7100003000(Ctx*);\nvoid f_7100004000(Ctx*);");
        let r = report(&s, Some(&norm_build(BID).unwrap()), &funcs, &[(0x7100003004, "inline".to_string(), "ours: frame update".to_string())]);
        assert_eq!(r.byte_clashes.len(), 1);
        let c = &r.byte_clashes[0];
        assert_eq!((c.first.0.as_str(), c.later.0.as_str(), c.at, c.bytes), ("A mod", "B mod", 0x1004, 4));
        // A and C both add 0x7100002000; C and D both say in hooks.txt that they hook our built-in site
        assert_eq!(r.shared_sites.iter().map(|x| x.addr).collect::<Vec<_>>(), vec![0x7100002000, 0x7100003004]);
        assert_eq!(r.shared_sites[1].by.iter().map(|(m, k, _)| (m.as_str(), k.as_str())).collect::<Vec<_>>(), vec![("C mod", "inline"), ("D mod", "inline")]);
        // B's byte at file 0x2000 is guest 0x7100001f00: no site there; file 0x3112 is inside A's midhook at 0x7100003010
        assert_eq!(r.patches_over_sites, vec![PatchOverSite { addr: 0x7100003010, site: ("A mod".into(), "A mod/exefs/a.sites:5".into()), patch: ("B mod".into(), "B mod/exefs/b.pchtxt".into()) }]);
        let starts: Vec<u64> = r.shared_functions.iter().map(|f| f.start).collect();
        // 0x7100000f00: A and B patch it; 0x7100001f00: A and C hook 0x7100002000, B patches; 0x7100003000: A and D hook it
        assert_eq!(starts, vec![0x7100000f00, 0x7100001f00, 0x7100003000]);
        // each mod's code described: the author's comments, the function, our own site in that function, the tables switch
        let a = r.code_mods.iter().find(|m| m.name == "A mod").unwrap();
        assert_eq!((a.patch_files, a.hooks.len(), a.tables_live), (1, 2, false));
        assert_eq!(a.hooks[0].note, "replaces the class check (second line)");
        assert_eq!((a.hooks[1].note.as_str(), a.hooks[1].function), ("skips the level cap", Some(0x7100003000)));
        assert_eq!(a.hooks[1].ours_in_function, Some((0x7100003004, "ours: frame update".to_string())));
        assert_eq!(a.hooks[0].ours_in_function, None);
        let d = r.code_mods.iter().find(|m| m.name == "D mod").unwrap();
        assert_eq!((d.dlls.clone(), d.tables_live, d.hooks[0].note.as_str()), (vec!["D.dll".to_string()], true, ""));
        // hooks.txt: the mod's own words, also for a hook on a built-in place; another version's lines are left out
        assert_eq!(d.about, "Doubles arena rewards");
        assert_eq!(d.hooks.len(), 2);
        assert_eq!((d.hooks[1].place.as_str(), d.hooks[1].kind.as_str(), d.hooks[1].note.as_str()), ("built-in", "inline", "adds the reward on our frame update"));
        let c = r.code_mods.iter().find(|m| m.name == "C mod").unwrap();
        assert_eq!((c.hooks[0].place.as_str(), c.hooks[0].note.as_str()), ("own", "lets every class use staves"));
        assert_eq!(c.hooks.iter().map(|h| h.place.as_str()).collect::<Vec<_>>(), vec!["own", "built-in", "unknown"]);
        // sites that follow one another share the comment above the first; a blank line or a new comment ends it
        assert!(built_in_sites(BID).iter().any(|(a, k, n)| *a == 0x710005d170 && k == "entryhook" && n == "frame update"));
        // a list's heading runs into its first block: the name is still the block's own
        for id in [BID, "BDE67CF40E0FE77113188F3AA9D01DD545C6B536"] {
            assert_eq!(built_in_sites(id)[0].2, "frame rate");
        }
        let (about, recs) = parse_hooks_txt("\u{feff}# note\nabout = Fixes #12 = done\nadd = not an address\n@nsobid-DB93B0125F4850601D61C3EDDE012F8EB2ECFE77\n0X7100000010 = swaps slot #2\n7100000014 = no prefix\n");
        assert_eq!(about, "Fixes #12 = done");
        assert_eq!(recs, vec![(norm_build(BID), 0x7100000010, "swaps slot #2".to_string())]);
        assert!(built_in_sites("00112233445566778899").is_empty());
        let (_, recs) = parse_sites("# one\ninline 0x7100000010\ninline 0x7100000014\n# two\ninline 0x7100000018\n\ninline 0x710000001c\n");
        assert_eq!(recs.iter().map(|r| r.3.as_str()).collect::<Vec<_>>(), vec!["one", "one", "two", ""]);
        let _ = fs::remove_dir_all(&dir);
    }
}
