//! obelisk-modmerge command line.
//!
//!   obelisk-modmerge info <table.bin>...        sizes, pointer and label counts, the first labels
//!   obelisk-modmerge roundtrip <folder>         reads and rewrites every table below the folder in memory and reports any whose
//!                                               bytes differ (nothing is written)
//!   obelisk-modmerge relayout <folder>          splits every table into objects, lays it out again and checks that the new
//!                                               file reads back to the same objects (nothing is written)
//!   obelisk-modmerge compare <dump.bin> <mod.bin>...   what each mod's copy changed against the dump's: added, removed and
//!                                               changed objects

use std::path::{Path, PathBuf};
use std::process::ExitCode;

use obelisk_modmerge::model::{compare, Model};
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

fn main() -> ExitCode {
    let args: Vec<String> = std::env::args().skip(1).collect();
    match args.first().map(String::as_str) {
        Some("info") if args.len() > 1 => info(&args[1..]),
        Some("roundtrip") if args.len() == 2 => roundtrip(&args[1]),
        Some("relayout") if args.len() == 2 => relayout(&args[1]),
        Some("compare") if args.len() > 2 => compare_cmd(&args[1], &args[2..]),
        _ => {
            eprintln!("usage: obelisk-modmerge info <table.bin>... | roundtrip <folder> | relayout <folder> | compare <dump.bin> <mod.bin>...");
            ExitCode::from(2)
        }
    }
}
