//! obelisk-modmerge command line.
//!
//!   obelisk-modmerge info <table.bin>...        sizes, pointer and label counts, the first labels
//!   obelisk-modmerge roundtrip <folder>         reads and rewrites every table below the folder in memory and reports any whose
//!                                               bytes differ (nothing is written)
//!   obelisk-modmerge relayout <folder>          splits every table into objects, lays it out again and checks that the new
//!                                               file reads back to the same objects (nothing is written)
//!   obelisk-modmerge compare <dump.bin> <mod.bin>...   what each mod's copy changed against the dump's: added, removed and
//!                                               changed objects
//!   obelisk-modmerge rows <table.bin>           the row lists found in a table (start, row size, rows, first row names)
//!   obelisk-modmerge diffrows <dump.bin> <mod.bin>     the mod's changes row by row: inserted rows (and the row they follow),
//!                                               deleted rows and changed rows
//!   obelisk-modmerge plan <dump.bin> <a.bin> <b.bin>   both mods against vanilla and each other: conflicts, rows merged field
//!                                               by field, rows both changed the same way, added rows moved out of a group
//!   obelisk-modmerge merge <dump.bin> <a.bin> <b.bin> <out.bin>   writes the merged table (A wins conflicts) to out.bin
//!   obelisk-modmerge relayout-one <in.bin> <out.bin>   writes a table laid out again, unchanged in content (a game test of
//!                                               the writer on its own)

use std::path::{Path, PathBuf};
use std::process::ExitCode;

use obelisk_modmerge::model::{compare, Model};
use obelisk_modmerge::merge3::{plan, Conflict, Pick, Source};
use obelisk_modmerge::rows::{diff_lists, View};
use obelisk_modmerge::write::{merge_two, MIN_ROWS};
use obelisk_modmerge::table::Table;

fn tables_below(dir: &Path, out: &mut Vec<PathBuf>) {
    let Ok(rd) = std::fs::read_dir(dir) else { return };
    let mut entries: Vec<_> = rd.flatten().collect();
    entries.sort_by_key(|e| e.file_name());
    for e in entries {
        let p = e.path();
        if p.is_dir() {
            tables_below(&p, out);
        } else if p.extension().is_some_and(|x| x.eq_ignore_ascii_case("bin")) {
            out.push(p);
        }
    }
}

fn info(files: &[String]) -> ExitCode {
    let mut bad = false;
    for f in files {
        match std::fs::read(f).map_err(|e| e.to_string()).and_then(|b| Table::read(&b).map_err(|e| e.to_string())) {
            Ok(t) => {
                println!("{f}: data {} bytes, {} pointers, {} labels", t.data.len(), t.pointers.len(), t.labels.len());
                for l in t.labels.iter().take(5) {
                    println!("  0x{:x} {}", l.at, l.name);
                }
            }
            Err(e) => {
                bad = true;
                eprintln!("{f}: {e}");
            }
        }
    }
    if bad { ExitCode::FAILURE } else { ExitCode::SUCCESS }
}

fn roundtrip(dir: &str) -> ExitCode {
    let mut files = Vec::new();
    tables_below(Path::new(dir), &mut files);
    let (mut same, mut differ, mut other) = (0, 0, 0);
    for p in &files {
        let Ok(b) = std::fs::read(p) else { continue };
        if !Table::looks_like(&b) {
            other += 1;
            println!("not a table: {}", p.display());
            continue;
        }
        match Table::read(&b) {
            Ok(t) if t.write() == b => same += 1,
            Ok(t) => {
                differ += 1;
                let w = t.write();
                let first = w.iter().zip(&b).position(|(x, y)| x != y).unwrap_or(w.len().min(b.len()));
                println!("DIFFERS: {} (first difference at 0x{first:x}, {} vs {} bytes)", p.display(), w.len(), b.len());
            }
            Err(e) => {
                differ += 1;
                println!("UNREADABLE: {}: {e}", p.display());
            }
        }
    }
    println!("{} .bin files: {same} round-trip byte for byte, {differ} differ or fail, {other} are not tables", files.len());
    if differ == 0 { ExitCode::SUCCESS } else { ExitCode::FAILURE }
}

fn read_table(p: &str) -> Result<Table, String> {
    let b = std::fs::read(p).map_err(|e| format!("{p}: {e}"))?;
    Table::read(&b).map_err(|e| format!("{p}: {e}"))
}

fn relayout(dir: &str) -> ExitCode {
    let mut files = Vec::new();
    tables_below(Path::new(dir), &mut files);
    let (mut ok, mut bad) = (0, 0);
    for p in &files {
        let Ok(b) = std::fs::read(p) else { continue };
        if !Table::looks_like(&b) {
            continue;
        }
        let Ok(t) = Table::read(&b) else { continue };
        let m = Model::from_table(&t);
        let out = m.to_table().write();
        match Table::read(&out) {
            Ok(t2) => {
                let m2 = Model::from_table(&t2);
                let same = m2.objects.len() == m.objects.len()
                    && m2.objects.iter().zip(&m.objects).all(|(x, y)| x.name == y.name && x.fields == y.fields && x.labelled == y.labelled);
                if same {
                    ok += 1;
                } else {
                    bad += 1;
                    let first = m2.objects.iter().zip(&m.objects).position(|(x, y)| x.name != y.name || x.fields != y.fields);
                    println!("CHANGED: {} ({} vs {} objects, first difference at object {:?})", p.display(), m.objects.len(), m2.objects.len(), first);
                }
            }
            Err(e) => {
                bad += 1;
                println!("UNREADABLE AFTER RELAYOUT: {}: {e}", p.display());
            }
        }
    }
    println!("{ok} tables lay out again to the same objects, {bad} do not");
    if bad == 0 { ExitCode::SUCCESS } else { ExitCode::FAILURE }
}

fn compare_cmd(base: &str, mods: &[String]) -> ExitCode {
    let b = match read_table(base) {
        Ok(t) => Model::from_table(&t),
        Err(e) => {
            eprintln!("{e}");
            return ExitCode::FAILURE;
        }
    };
    println!("{base}: {} objects", b.objects.len());
    for m in mods {
        let mm = match read_table(m) {
            Ok(t) => Model::from_table(&t),
            Err(e) => {
                eprintln!("{e}");
                continue;
            }
        };
        let c = compare(&b, &mm);
        println!("{m}: {} objects; {} added, {} removed, {} changed", mm.objects.len(), c.added.len(), c.removed.len(), c.changed.len());
        for n in c.added.iter().take(15) {
            println!("  + {n}");
        }
        for n in c.removed.iter().take(15) {
            println!("  - {n}");
        }
        for (n, d) in c.changed.iter().take(25) {
            match d {
                Some(f) => println!("  ~ {n} (fields {f:?})"),
                None => println!("  ~ {n} (other shape)"),
            }
        }
    }
    ExitCode::SUCCESS
}


fn rows_cmd(p: &str) -> ExitCode {
    let t = match read_table(p) {
        Ok(t) => t,
        Err(e) => {
            eprintln!("{e}");
            return ExitCode::FAILURE;
        }
    };
    let t0 = std::time::Instant::now();
    let v = View::new(&t);
    eprintln!("view: {:?}, {} starts, {} slots", t0.elapsed(), v.starts.len(), v.slots.len());
    let lists = v.row_lists(MIN_ROWS);
    eprintln!("row lists: {:?}", t0.elapsed());
    for l in lists {
        let names: Vec<String> = (0..l.count.min(4)).map(|i| v.row_name(l.row_at(i), l.stride)).collect();
        println!("0x{:x}: {} rows of 0x{:x} bytes; {}", l.start, l.count, l.stride, names.join(", "));
    }
    ExitCode::SUCCESS
}

fn diffrows_cmd(base: &str, m: &str) -> ExitCode {
    let (ta, tb) = match (read_table(base), read_table(m)) {
        (Ok(a), Ok(b)) => (a, b),
        (Err(e), _) | (_, Err(e)) => {
            eprintln!("{e}");
            return ExitCode::FAILURE;
        }
    };
    let (va, vb) = (View::new(&ta), View::new(&tb));
    let (la, lb) = (va.row_lists(MIN_ROWS), vb.row_lists(MIN_ROWS));
    // pair the lists in order, by row size
    let mut j = 0;
    for a in &la {
        let Some(k) = lb[j..].iter().position(|b| b.stride == a.stride) else {
            println!("list 0x{:x} ({} rows of 0x{:x}): not found in the mod", a.start, a.count, a.stride);
            continue;
        };
        let b = &lb[j + k];
        j += k + 1;
        let d = diff_lists(&va, a, &vb, b);
        if d.inserted.is_empty() && d.deleted.is_empty() && d.changed.is_empty() {
            continue;
        }
        println!("list of 0x{:x}-byte rows ({} in the dump, {} in the mod): {} same, {} inserted, {} deleted, {} changed",
                 a.stride, d.rows_base, d.rows_mod, d.same, d.inserted.len(), d.deleted.len(), d.changed.len());
        for (_, n, after) in d.inserted.iter().take(30) {
            println!("  + {n}   (after {})", after.as_deref().unwrap_or("the start"));
        }
        for (_, n) in d.deleted.iter().take(15) {
            println!("  - {n}");
        }
        for (_, _, n) in d.changed.iter().take(30) {
            println!("  ~ {n}");
        }
    }
    ExitCode::SUCCESS
}

fn plan_cmd(base: &str, a: &str, b: &str) -> ExitCode {
    let (t0, ta, tb) = match (read_table(base), read_table(a), read_table(b)) {
        (Ok(x), Ok(y), Ok(z)) => (x, y, z),
        (Err(e), _, _) | (_, Err(e), _) | (_, _, Err(e)) => {
            eprintln!("{e}");
            return ExitCode::FAILURE;
        }
    };
    let (v0, va, vb) = (View::new(&t0), View::new(&ta), View::new(&tb));
    let (l0, la, lb) = (v0.row_lists(MIN_ROWS), va.row_lists(MIN_ROWS), vb.row_lists(MIN_ROWS));
    let (mut ja, mut jb) = (0, 0);
    for l in &l0 {
        let fa = la[ja..].iter().position(|x| x.stride == l.stride);
        let fb = lb[jb..].iter().position(|x| x.stride == l.stride);
        let (Some(ka), Some(kb)) = (fa, fb) else { continue };
        let (xa, xb) = (&la[ja + ka], &lb[jb + kb]);
        ja += ka + 1;
        jb += kb + 1;
        let p = plan(&v0, l, &va, xa, &vb, xb);
        let from_a = p.rows.iter().filter(|r| matches!(r, Source::A(_))).count();
        let from_b = p.rows.iter().filter(|r| matches!(r, Source::B(_))).count();
        if from_a == 0 && from_b == 0 && p.field_merges.is_empty() && p.conflicts.is_empty() {
            continue;
        }
        println!("list of 0x{:x}-byte rows: {} vanilla -> {} merged ({} rows from A, {} from B, {} changed the same way by both, {} merged field by field, {} added by both and kept once, {} conflicts)",
                 l.stride, l.count, p.rows.len(), from_a, from_b, p.agreed, p.field_merges.len(), p.duplicates, p.conflicts.len());
        let vname = |x: usize| v0.row_name(l.row_at(x as u64), l.stride);
        for c in &p.conflicts {
            match c {
                Conflict::SameField(x, f) => println!("  CONFLICT: both changed {} at field(s) {:x?} differently (A kept unless picked: row {x})", vname(*x), f),
                Conflict::ChangedDeleted(x, who) => println!("  CONFLICT: {} deleted {}, the other mod changed it (change kept unless picked: row {x})", who, vname(*x)),
            }
        }
        for (x, _) in &p.field_merges {
            println!("  merged field by field: {}", vname(*x));
        }
        for (from, to, g) in &p.moved {
            println!("  moved B's added rows from after {} to after {} (out of group {g})",
                     from.map(vname).unwrap_or_default(), to.map(vname).unwrap_or_default());
        }
    }
    ExitCode::SUCCESS
}

/// Vanilla's lists paired with A's and B's (in order, by row size).
fn parse_pick(t: &str) -> Option<Pick> {
    match t.to_ascii_lowercase().as_str() {
        "a" => Some(Pick::A),
        "b" => Some(Pick::B),
        "both" => Some(Pick::Both),
        _ => None,
    }
}

/// `merge <dump> <a> <b> <out> [--all a|b|both] [--pick <row>=a|b|both]...`: a row is the vanilla row's number or name as
/// `plan` prints it; --all answers every conflict no --pick names.
fn merge_cmd(args: &[String]) -> ExitCode {
    let (base, a, b, out) = (&args[0], &args[1], &args[2], &args[3]);
    let mut all: Option<Pick> = None;
    let mut picks: Vec<(String, Pick)> = Vec::new();
    let mut i = 4;
    while i < args.len() {
        let ok = match (args[i].as_str(), args.get(i + 1)) {
            ("--all", Some(v)) => parse_pick(v).map(|p| all = Some(p)).is_some(),
            ("--pick", Some(v)) => v.rsplit_once('=').and_then(|(r, w)| Some(picks.push((r.to_string(), parse_pick(w)?)))).is_some(),
            _ => false,
        };
        if !ok {
            eprintln!("usage: fateloom-cli merge <dump.bin> <a.bin> <b.bin> <out.bin> [--all a|b|both] [--pick <row>=a|b|both]...");
            return ExitCode::from(2);
        }
        i += 2;
    }
    let (t0, ta, tb) = match (read_table(base), read_table(a), read_table(b)) {
        (Ok(x), Ok(y), Ok(z)) => (x, y, z),
        (Err(e), _, _) | (_, Err(e), _) | (_, _, Err(e)) => {
            eprintln!("{e}");
            return ExitCode::FAILURE;
        }
    };
    let choose = |name: &str, x: usize| picks.iter().rev().find(|(r, _)| *r == x.to_string() || r == name).map(|(_, w)| *w).or(all);
    let (merged, r) = merge_two(&t0, &ta, &tb, &choose);
    for c in &r.conflicts {
        match c.picked {
            Some(w) => println!("  {} (row {}): {}; picked {:?}", c.row, c.index, c.what, w),
            None => println!("  CONFLICT {} (row {}): {}; default kept", c.row, c.index, c.what),
        }
    }
    let bytes = merged.write();
    if let Err(e) = Table::read(&bytes) {
        eprintln!("the merged table does not read back: {e}");
        return ExitCode::FAILURE;
    }
    if let Err(e) = std::fs::write(out, &bytes) {
        eprintln!("{out}: {e}");
        return ExitCode::FAILURE;
    }
    let picked = r.conflicts.iter().filter(|c| c.picked.is_some()).count();
    println!("{out}: {} bytes, {} lists merged, {picked} conflicts picked, {} left (default kept)", bytes.len(), r.lists, r.conflicts.len() - picked);
    ExitCode::SUCCESS
}

fn relayout_one(inp: &str, out: &str) -> ExitCode {
    match read_table(inp) {
        Ok(t) => {
            let b = Model::from_table(&t).to_table().write();
            match std::fs::write(out, &b) {
                Ok(()) => {
                    println!("{out}: {} bytes ({} before)", b.len(), t.write().len());
                    ExitCode::SUCCESS
                }
                Err(e) => {
                    eprintln!("{out}: {e}");
                    ExitCode::FAILURE
                }
            }
        }
        Err(e) => {
            eprintln!("{e}");
            ExitCode::FAILURE
        }
    }
}

/// `code <mods folder> [--main <build id>] [--functions <file>]`: code conflicts between the installed mods.
fn code_cmd(args: &[String]) -> ExitCode {
    use obelisk_modmerge::code::{build_of_mods, built_in_sites, kind_words, norm_build, parse_sites, read_function_starts, report, scan};
    let mut main_build = None;
    let mut ours: Vec<(u64, String, String)> = Vec::new();
    // a capture run's list (ObeliskChamber.exe --capture-edits): which DLL edits which table files
    let mut edits: Option<Vec<obelisk_modmerge::folder::DllEdit>> = None;
    let mut funcs = std::collections::BTreeSet::new();
    let mut i = 1;
    while i < args.len() {
        match (args[i].as_str(), args.get(i + 1)) {
            ("--main", Some(b)) => main_build = norm_build(b),
            ("--functions", Some(f)) => match std::fs::read_to_string(f) {
                Ok(t) => funcs = read_function_starts(&t),
                Err(e) => {
                    eprintln!("{f}: {e}");
                    return ExitCode::FAILURE;
                }
            },
            ("--dll-edits", Some(d)) => match obelisk_modmerge::folder::read_dll_edits(Path::new(d)) {
                Ok(e) => edits = Some(e),
                Err(e) => {
                    eprintln!("{e}");
                    return ExitCode::FAILURE;
                }
            },
            ("--our-sites", Some(f)) => match std::fs::read_to_string(f) {
                Ok(t) => {
                    let (b, recs) = parse_sites(&t);
                    // our list names its build in its folder, not in an @nsobid line: take it as given for the build asked for
                    let _ = b;
                    ours = recs.into_iter().map(|(_, kind, a, note)| (a, kind, note)).collect();
                }
                Err(e) => {
                    eprintln!("{f}: {e}");
                    return ExitCode::FAILURE;
                }
            },
            _ => {
                eprintln!("usage: fateloom-cli code <mods folder> [--main <build id>] [--functions <file>] [--our-sites <main.sites>] [--dll-edits <capture folder>]");
                return ExitCode::from(2);
            }
        }
        i += 2;
    }
    let s = scan(Path::new(&args[0]));
    println!("{} mods, {} patch files, {} hook sites{}", s.mods.len(), s.patches.len(), s.sites.len(),
             if funcs.is_empty() { String::new() } else { format!(", {} game functions", funcs.len()) });
    for p in &s.problems {
        println!("  note: {p}");
    }
    // Obelisk Chamber's own hook places: the list built into the tool for the game version (--main, else the one the mods name)
    if ours.is_empty() {
        if let Some(b) = main_build.clone().or_else(|| build_of_mods(&s)) {
            ours = built_in_sites(&b);
            if main_build.is_none() {
                main_build = Some(b);
            }
        }
    }
    if ours.is_empty() {
        println!("  note: Obelisk Chamber's own hook places are not checked: the mods name {}; pass --main <build ID of the game's main>",
                 if main_build.is_some() { "a game version this tool has no list for" } else { "no game version, or more than one" });
    }
    let r = report(&s, main_build.as_deref(), &funcs, &ours);
    println!("mods with code: {}", r.code_mods.len());
    for m in &r.code_mods {
        let mut has = Vec::new();
        if !m.dlls.is_empty() {
            has.push(format!("DLL {}", m.dlls.join(", ")));
        }
        if m.patch_files > 0 {
            has.push(format!("{} patch file(s)", m.patch_files));
        }
        let own = m.hooks.iter().filter(|h| h.place == "own").count();
        has.push(format!("{own} hook site(s) of its own"));
        if m.hooks.len() > own {
            has.push(format!("{} hook(s) on other places", m.hooks.len() - own));
        }
        println!("  {}: {}", m.name, has.join("; "));
        if !m.about.is_empty() {
            println!("    about: {}", m.about);
        }
        if !m.dlls.is_empty() {
            // the capture run names a mod by its folder's own name
            // the capture run names a mod by its path below the mods folder (older lists: its folder's own name)
            let folder = m.name.rsplit(['/', '\\']).next().unwrap_or(&m.name);
            let files: Option<Vec<String>> = edits.as_ref().map(|es| {
                let mut f: Vec<String> = es.iter().filter(|e| e.folder.eq_ignore_ascii_case(&m.name) || e.folder.eq_ignore_ascii_case(folder)).map(|e| e.key.clone()).collect();
                f.sort();
                f.dedup();
                f
            });
            let what = match (&files, m.tables_live) {
                (Some(f), _) if f.is_empty() => "none: this DLL edits no game file, so it has no part in the table merge".to_string(),
                (Some(f), true) => format!("{} - kept out of the merged mod (merge_tables = off): the game runs them at each start", f.join(", ")),
                (Some(f), false) => format!("{} - put into the merged mod", f.join(", ")),
                (None, true) => "kept out of the merged mod (merge_tables = off): the game runs them at each start".to_string(),
                (None, false) => "not known without a capture run (--dll-edits); any it makes go into the merged mod".to_string(),
            };
            println!("    table edits: {what}");
            if m.hooks.is_empty() {
                println!("    hooks: none of its own and no hooks.txt; a DLL may still hook Obelisk Chamber's places, which then only shows while the game runs");
            }
        }
        for h in &m.hooks {
            let f = h.function.map(|f| format!(" in f_{f:x}")).unwrap_or_default();
            let place = match h.place.as_str() {
                "built-in" => " (a place Obelisk Chamber provides)",
                "another mod's" => " (a place another mod adds)",
                "unknown" => " (no hook place is known at this address: the hook would not run)",
                "not checked" => " (not one of the mod's own places; not checked against Obelisk Chamber's, see the note above)",
                _ => "",
            };
            println!("    {} 0x{:x}{f}{place}: {}", h.kind, h.addr, if h.kind == "hook" { "kind not known" } else { kind_words(&h.kind) });
            println!("      what it does: {}", if h.note.is_empty() { "the mod does not say (no hooks.txt line, no comment in its .sites file)" } else { &h.note });
            if let Some((a, what)) = &h.ours_in_function {
                println!("      Obelisk Chamber hooks {} too (0x{a:x}): {}", if *a == h.addr { "this instruction" } else { "this function" }, if what.is_empty() { "no comment" } else { what });
            }
        }
    }
    println!("same bytes patched by two mods: {}", r.byte_clashes.len());
    for c in &r.byte_clashes {
        println!("  {} bytes from offset 0x{:x}: {} ({}) then {} ({}) - {} wins", c.bytes, c.at, c.first.0, c.first.1, c.later.0, c.later.1, c.later.0);
    }
    println!("places two or more mods hook: {}", r.shared_sites.len());
    for x in &r.shared_sites {
        let by: Vec<String> = x.by.iter().map(|(m, k, at)| format!("{m} {k} ({at})")).collect();
        println!("  0x{:x}: {}", x.addr, by.join(", "));
        println!("    {}", if x.by.iter().all(|(_, k, _)| k == "inline") { "every mod's hook runs, in the order the mods load" } else { "the hooks run in the order the mods load; the first that says it handled the call stops the ones after it" });
    }
    println!("patches over another mod's hook site: {}", r.patches_over_sites.len());
    for x in &r.patches_over_sites {
        println!("  0x{:x}: {} ({}) patches {}'s site ({})", x.addr, x.patch.0, x.patch.1, x.site.0, x.site.1);
    }
    if funcs.is_empty() {
        println!("functions changed by several mods: not checked (pass --functions <funcs.h or list>)");
    } else {
        println!("functions changed or hooked by several mods: {}", r.shared_functions.len());
        for x in &r.shared_functions {
            let by: Vec<String> = x.by.iter().map(|(m, k, at)| format!("{m} {k} ({at})")).collect();
            println!("  f_{:x}: {}", x.start, by.join(", "));
        }
    }
    ExitCode::SUCCESS
}

/// `merge-folder <dump romfs> <mods folder> [--out <name>] [--last-wins] [--dry-run] [--patch <update romfs>] [--dll-edits <capture folder>] [--all a|b|both] [--pick <row>=a|b|both]...`
fn merge_folder_cmd(args: &[String]) -> ExitCode {
    use obelisk_modmerge::folder::{merge_folder, Dump, Outcome};
    let (dump, mods) = (&args[0], &args[1]);
    let (mut out, mut first_wins, mut write, mut all) = (None::<String>, true, true, None);
    let mut dll_dir: Option<String> = None;
    let mut patch: Option<String> = None;
    let mut picks: Vec<(String, Pick)> = Vec::new();
    let mut i = 2;
    while i < args.len() {
        let (k, v) = (args[i].as_str(), args.get(i + 1));
        let step = match (k, v) {
            ("--last-wins", _) => { first_wins = false; 1 }
            ("--dry-run", _) => { write = false; 1 }
            ("--out", Some(v)) => { out = Some(v.clone()); 2 }
            ("--dll-edits", Some(v)) => { dll_dir = Some(v.clone()); 2 }
            ("--patch", Some(v)) => { patch = Some(v.clone()); 2 }
            ("--all", Some(v)) => match parse_pick(v) { Some(p) => { all = Some(p); 2 } None => 0 },
            ("--pick", Some(v)) => match v.rsplit_once('=').and_then(|(r, w)| Some((r.to_string(), parse_pick(w)?))) { Some(p) => { picks.push(p); 2 } None => 0 },
            _ => 0,
        };
        if step == 0 {
            eprintln!("usage: fateloom-cli merge-folder <dump romfs> <mods folder> [--out <name>] [--last-wins] [--dry-run] [--patch <update romfs>] [--dll-edits <capture folder>] [--all a|b|both] [--pick <row>=a|b|both]...");
            return ExitCode::from(2);
        }
        i += step;
    }
    // the host decides which mod wins a file (emulators: the first; fefw-recomp and EmblemWeave: the last)
    if obelisk_modmerge::host::kind() != obelisk_modmerge::host::Kind::ObeliskChamber {
        first_wins = !obelisk_modmerge::host::last_wins();
    }
    // the merged mod must win every file it holds: first by name bytes, or last ignoring case with [fs] mod_priority = last
    let out = out.unwrap_or_else(|| if first_wins { "00-Merged".into() } else { "zz-Merged".into() });
    // a merged mod left under the other name (00-/zz-Merged) would still load beside the new one: take it over
    if write {
        if let Err(e) = obelisk_modmerge::folder::adopt_other_name(Path::new(mods), &out) {
            eprintln!("{e}");
            return ExitCode::FAILURE;
        }
    }
    // --pick and --all answer first; a conflict they leave open gets the pick the last merge used for it (picks.tsv)
    let saved = obelisk_modmerge::folder::read_picks(&Path::new(mods).join(&out));
    let choose = |path: &str, row: &str, x: usize, incoming: &str| {
        picks.iter().rev().find(|(r, _)| *r == x.to_string() || r == row).map(|(_, w)| *w).or(all).or_else(|| saved.iter().rev().find(|p| p.fits(path, row, x, incoming)).map(|p| p.pick))
    };
    let rep = match merge_folder(&Dump::new(Path::new(dump), patch.as_deref().map(Path::new)), Path::new(mods), &out, first_wins, write, dll_dir.as_deref().map(Path::new), &choose) {
        Ok(r) => r,
        Err(e) => {
            eprintln!("{e}");
            return ExitCode::FAILURE;
        }
    };
    println!("{} mods with RomFS files; {} files in two or more mods", rep.mods.len(), rep.files.len());
    for (m, f, why) in &rep.kept_live {
        println!("  {m}'s edit of {f} is left to the game: {why}");
    }
    for f in &rep.files {
        match &f.outcome {
            Outcome::Merged { steps } => {
                let n: usize = steps.iter().map(|(_, c)| c.len()).sum();
                println!("  merged {} ({}): {} conflict(s)", f.path, f.mods.join(" + "), n);
                for (m, cs) in steps {
                    for c in cs {
                        let how = c.picked.map(|w| format!("picked {w:?}")).unwrap_or_else(|| "earlier mod kept".into());
                        println!("    with {m}: {} (row {}): {}; {how}", c.row, c.index, c.what);
                    }
                }
            }
            Outcome::WholeFile { why, used } => println!("  not merged {} ({}): {why}; the game uses {used}'s", f.path, f.mods.join(", ")),
        }
    }
    for w in &rep.written {
        println!("  wrote {}", w.display());
    }
    ExitCode::SUCCESS
}

/// `refresh <dump romfs> <mods folder> [--exe <ObeliskChamber.exe>] [--capture-to <folder>] [--run-in <game folder>] [--out <name>] [--last-wins]`
fn refresh_cmd(args: &[String]) -> ExitCode {
    use obelisk_modmerge::folder::{refresh, Dump, Refresh};
    let (dump, mods) = (Path::new(&args[0]), Path::new(&args[1]));
    let (mut exe, mut cap, mut out, mut first_wins) = (None::<PathBuf>, None::<PathBuf>, None::<String>, true);
    let mut patch: Option<PathBuf> = None;
    let mut run_in: Option<PathBuf> = None;
    // whether the player named the mod priority; without it the merged mod that is there says which it was made for
    let mut said = false;
    let mut i = 2;
    while i < args.len() {
        let (k, v) = (args[i].as_str(), args.get(i + 1));
        let step = match (k, v) {
            ("--last-wins", _) => { first_wins = false; said = true; 1 }
            ("--first-wins", _) => { first_wins = true; said = true; 1 }
            ("--exe", Some(v)) => { exe = Some(PathBuf::from(v)); 2 }
            ("--capture-to", Some(v)) => { cap = Some(PathBuf::from(v)); 2 }
            ("--run-in", Some(v)) => { run_in = Some(PathBuf::from(v)); 2 }
            ("--patch", Some(v)) => { patch = Some(PathBuf::from(v)); 2 }
            ("--out", Some(v)) => { out = Some(v.clone()); 2 }
            _ => 0,
        };
        if step == 0 {
            eprintln!("usage: fateloom-cli refresh <dump romfs> <mods folder> [--exe <ObeliskChamber.exe>] [--capture-to <folder>] [--run-in <game folder>] [--out <name>] [--first-wins | --last-wins] [--patch <update romfs>]");
            return ExitCode::from(2);
        }
        i += step;
    }
    if obelisk_modmerge::host::kind() != obelisk_modmerge::host::Kind::ObeliskChamber {
        first_wins = !obelisk_modmerge::host::last_wins();
        said = true;
    }
    if !said && out.is_none() && !mods.join("00-Merged").exists() && mods.join("zz-Merged").join(obelisk_modmerge::folder::MARKER).is_file() {
        first_wins = false;
    }
    let out = out.unwrap_or_else(|| if first_wins { "00-Merged".into() } else { "zz-Merged".into() });
    if said {
        // the priority was changed since the merge: the merged mod made under the other name is taken over
        if let Err(e) = obelisk_modmerge::folder::adopt_other_name(mods, &out) {
            eprintln!("{e}");
            return ExitCode::FAILURE;
        }
    }
    let cap = cap.unwrap_or_else(|| mods.parent().unwrap_or(Path::new(".")).join("mod_edits_capture"));
    // the capture runs in the game's folder (its ini names the mods and RomFS): the exe's own folder unless --run-in says otherwise
    let run_in = run_in.or_else(|| exe.as_ref().and_then(|e| e.parent().map(Path::to_path_buf))).unwrap_or_else(|| PathBuf::from("."));
    match refresh(&Dump::new(dump, patch.as_deref()), mods, &out, first_wins, exe.as_deref().map(|e| (e, run_in.as_path())), &cap) {
        Ok(Refresh::NoMerge) => println!("no merged mod ({out}): nothing to do"),
        Ok(Refresh::UpToDate) => println!("{out} is up to date"),
        Ok(Refresh::Recorded) => println!("{out} was made before merges kept a record: recorded the mods as they are now, not made again"),
        Ok(Refresh::Remade { why, captured, capture_failed, report }) => {
            println!("{out} made again: {why}{}", if captured { " (code mods' edits captured)" } else { "" });
            if let Some(e) = capture_failed {
                println!("  code mods' edits not captured ({e}): merged from the data mods; the game runs the code mods' edits itself");
            }
            for (m, f, why) in &report.kept_live {
                println!("  {m}'s edit of {f} is left to the game: {why}");
            }
            for f in &report.files {
                println!("  {} ({})", f.path, f.mods.join(" + "));
            }
        }
        Err(e) => {
            eprintln!("{e}");
            return ExitCode::FAILURE;
        }
    }
    ExitCode::SUCCESS
}

/// Started with no arguments (a double-click in Explorer): a short help screen that waits for Enter, so the window does not
/// close before it can be read.
fn help_and_wait() -> ExitCode {
    println!("Fateloom command line - mod merger for Fire Emblem: Fortune's Weave mods");
    println!();
    println!("For the window version, open Fateloom.exe. This one runs from a terminal: open one in this folder");
    println!("(in Explorer: type cmd in the address bar and press Enter) and run one of:");
    println!();
    println!("  fateloom-cli code <mods folder>");
    println!("      what every code mod hooks or patches, and where mods clash");
    println!("  fateloom-cli merge-folder <game romfs folder> <mods folder> --dry-run");
    println!("      which data tables two or more mods change, and how they would merge");
    println!("  fateloom-cli merge-folder <game romfs folder> <mods folder>");
    println!("      writes the merged mod, 00-Merged, into the mods folder (your mods are not changed)");
    println!("  fateloom-cli refresh <game romfs folder> <mods folder> [--exe <ObeliskChamber.exe>]");
    println!("      makes 00-Merged again after you change your mods");
    println!();
    println!("Add --plays-on yuzu (Eden and its forks), --plays-on fefw-recomp or --plays-on emblemweave when you don't play on ObeliskChamber.");
    println!();
    println!("Example:");
    println!("  fateloom-cli merge-folder \"D:\\dump\\romfs\" \"%APPDATA%\\eden\\load\\<title id>\" --plays-on yuzu --dry-run");
    println!();
    println!("More in README.md beside this program.");
    println!();
    print!("Press Enter to close.");
    use std::io::Write;
    let _ = std::io::stdout().flush();
    let mut line = String::new();
    let _ = std::io::stdin().read_line(&mut line);
    ExitCode::SUCCESS
}

fn main() -> ExitCode {
    let mut args: Vec<String> = std::env::args().skip(1).collect();
    if args.is_empty() {
        return help_and_wait();
    }
    // `--plays-on yuzu|ryujinx|obeliskchamber` anywhere: read the mods folder by that program's rules (default ObeliskChamber)
    if let Some(i) = args.iter().position(|a| a == "--plays-on") {
        let kind = match args.get(i + 1).map(|v| v.to_ascii_lowercase()).as_deref() {
            Some("yuzu" | "eden") => obelisk_modmerge::host::Kind::YuzuFamily,
            Some("ryujinx") => obelisk_modmerge::host::Kind::Ryujinx,
            Some("fefw-recomp") => obelisk_modmerge::host::Kind::FefwRecomp,
            Some("emblemweave") => obelisk_modmerge::host::Kind::EmblemWeave,
            Some("obeliskchamber") => obelisk_modmerge::host::Kind::ObeliskChamber,
            _ => {
                eprintln!("--plays-on takes yuzu, fefw-recomp, emblemweave, ryujinx or obeliskchamber");
                return ExitCode::from(2);
            }
        };
        args.drain(i..i + 2);
        obelisk_modmerge::host::set(obelisk_modmerge::host::Host { kind, ..Default::default() });
    }
    match args.first().map(String::as_str) {
        Some("info") if args.len() > 1 => info(&args[1..]),
        Some("roundtrip") if args.len() == 2 => roundtrip(&args[1]),
        Some("relayout") if args.len() == 2 => relayout(&args[1]),
        Some("rows") if args.len() == 2 => rows_cmd(&args[1]),
        Some("diffrows") if args.len() == 3 => diffrows_cmd(&args[1], &args[2]),
        Some("plan") if args.len() == 4 => plan_cmd(&args[1], &args[2], &args[3]),
        Some("merge") if args.len() >= 5 => merge_cmd(&args[1..]),
        Some("relayout-one") if args.len() == 3 => relayout_one(&args[1], &args[2]),
        Some("refresh") if args.len() >= 3 => refresh_cmd(&args[1..]),
        Some("merge-folder") if args.len() >= 3 => merge_folder_cmd(&args[1..]),
        Some("code") if args.len() >= 2 => code_cmd(&args[1..]),
        Some("compare") if args.len() > 2 => compare_cmd(&args[1], &args[2..]),
        _ => {
            eprintln!("usage: fateloom-cli info <table.bin>... | roundtrip <folder> | relayout <folder> | compare <dump.bin> <mod.bin>... | rows <table.bin> | diffrows <dump.bin> <mod.bin> | plan <dump.bin> <a.bin> <b.bin> | merge <dump.bin> <a.bin> <b.bin> <out.bin> [--all a|b|both] [--pick <row>=a|b|both]... | relayout-one <in.bin> <out.bin> | code <mods folder> [--main <build id>] [--functions <file>] | merge-folder <dump romfs> <mods folder> [--out <name>] [--last-wins] [--dry-run] [--patch <update romfs>] [--dll-edits <capture folder>] [--all a|b|both] [--pick <row>=a|b|both]... | refresh <dump romfs> <mods folder> [--exe <exe>] [--capture-to <folder>]");
            ExitCode::from(2)
        }
    }
}
