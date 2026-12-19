//! Writes a merged table: vanilla with two mods' row changes applied as merge3 planned them.
//!
//! The table is split into objects with every row of every planned list as its own object (model.rs). The merged table is then
//! vanilla's objects in order, with each planned list's rows replaced by the plan's rows:
//! - a vanilla row stays as it is (other records that point to it still do);
//! - a mod's row is copied in from that mod's table, and so is everything it points to that is not a string (its conditions,
//!   sub-lists), placed after vanilla's objects; strings are kept by their text, so the name block is built afresh;
//! - a row both mods changed in different fields is the first mod's copy with the second mod's changed fields laid over it.
//! Row numbers (rows.rs counter_fields) are written again from the first row's, in vanilla's step, so they count without gaps.
//! The result goes through model.rs to_table, which lays every object out again (checked to read back the same on every table
//! of a dump).

use std::collections::{BTreeSet, HashMap};

use crate::merge3::{plan, Conflict, Lists, Pick, Plan, Source};
use crate::model::{Field, Model, Object, Ref};
use crate::rows::{RowList, View};
use crate::table::Table;

/// One planned list: vanilla's, A's and B's copies and the plan.
pub struct ListPlan<'p> {
    pub l0: RowList,
    pub la: RowList,
    pub lb: RowList,
    pub plan: &'p Plan,
}

fn row_starts(lists: &[&RowList]) -> BTreeSet<u64> {
    lists.iter().flat_map(|l| (0..l.count).map(move |i| l.row_at(i))).collect()
}

/// Copies object `name` of `from` (and what it points to, not strings) into `out` under `prefix`, once each.
fn copy_deep(from: &Model, by_name: &HashMap<&str, usize>, name: &str, prefix: &str, done: &mut HashMap<String, ()>, out: &mut Vec<Object>) {
    let new_name = format!("{prefix}{name}");
    if done.contains_key(&new_name) {
        return;
    }
    done.insert(new_name.clone(), ());
    let Some(&i) = by_name.get(name) else { return };
    let o = &from.objects[i];
    let mut copy = o.clone();
    copy.name = new_name;
    copy.labelled = false;
    let mut follow = Vec::new();
    for f in copy.fields.iter_mut() {
        if let Field::Ptr(r) = f {
            match r {
                Ref::Obj(n) => {
                    follow.push(n.clone());
                    *n = format!("{prefix}{n}");
                }
                Ref::Inside(n, _) if n != "<outside>" => {
                    follow.push(n.clone());
                    *n = format!("{prefix}{n}");
                }
                _ => {}
            }
        }
    }
    out.push(copy);
    for n in follow {
        copy_deep(from, by_name, &n, prefix, done, out);
    }
}

/// A mod's row as a new object of the merged table, with its sub-records queued for copying.
fn mod_row(m: &Model, idx: &HashMap<u64, usize>, by_name: &HashMap<&str, usize>, at: u64, prefix: &str, done: &mut HashMap<String, ()>, tail: &mut Vec<Object>) -> Object {
    let o = &m.objects[idx[&at]];
    let mut row = o.clone();
    row.name = format!("{prefix}{}", o.name);
    // a labelled row keeps its label (the game finds some rows by it); merge_tables drops a label vanilla already has
    let mut follow = Vec::new();
    for f in row.fields.iter_mut() {
        if let Field::Ptr(r) = f {
            match r {
                Ref::Obj(n) | Ref::Inside(n, _) if n != "<outside>" => {
                    follow.push(n.clone());
                    *n = format!("{prefix}{n}");
                }
                _ => {}
            }
        }
    }
    for n in follow {
        copy_deep(m, by_name, &n, prefix, done, tail);
    }
    row
}

/// Byte offset -> (field index, offset in it) of an object's fields.
fn field_at(o: &Object, off: u64) -> Option<(usize, usize)> {
    let mut at = 0u64;
    for (i, f) in o.fields.iter().enumerate() {
        let len = match f { Field::Bytes(b) => b.len() as u64, Field::Ptr(_) => 8 };
        if off < at + len {
            return Some((i, (off - at) as usize));
        }
        at += len;
    }
    None
}

fn set_u16(o: &mut Object, off: u64, v: u16) {
    if let Some((i, k)) = field_at(o, off) {
        if let Field::Bytes(b) = &mut o.fields[i] {
            if k + 2 <= b.len() {
                b[k..k + 2].copy_from_slice(&v.to_le_bytes());
            }
        }
    }
}

fn get_u16(o: &Object, off: u64) -> Option<u16> {
    let (i, k) = field_at(o, off)?;
    match &o.fields[i] {
        Field::Bytes(b) if k + 2 <= b.len() => Some(u16::from_le_bytes([b[k], b[k + 1]])),
        _ => None,
    }
}

/// Lays B's changed 8-byte fields (against vanilla) over A's copy of a row: both rows are objects of the merged table, B's
/// already renamed into it.
fn overlay(a_row: &mut Object, b_row: &Object, v_row: &Object, stride: u64) {
    // field by field on 8-byte units: where B differs from vanilla, take B's unit
    let units = |o: &Object| -> Vec<Field> {
        let mut out = Vec::new();
        for f in &o.fields {
            match f {
                Field::Ptr(_) => out.push(f.clone()),
                Field::Bytes(b) => {
                    for c in b.chunks(8) {
                        out.push(Field::Bytes(c.to_vec()));
                    }
                }
            }
        }
        out
    };
    let (mut ua, ub, uv) = (units(a_row), units(b_row), units(v_row));
    if ua.len() != ub.len() || ub.len() != uv.len() {
        return; // different shapes: keep A's (merge3 reports such rows as conflicts)
    }
    let same = |x: &Field, y: &Field| match (x, y) {
        (Field::Ptr(Ref::Obj(p)), Field::Ptr(Ref::Obj(q))) => p.rsplit(':').next() == q.rsplit(':').next(),
        _ => x == y,
    };
    for i in 0..ua.len() {
        if !same(&ub[i], &uv[i]) {
            ua[i] = ub[i].clone();
        }
    }
    a_row.fields = ua;
    let _ = stride;
}

/// The merged table. `lists` are the planned lists (vanilla, A and B copies with their plans).
pub fn merge_tables(t0: &Table, ta: &Table, tb: &Table, lists: &[ListPlan]) -> Table {
    let v0 = View::new(t0);
    let m0 = Model::from_table_split(t0, &row_starts(&lists.iter().map(|l| &l.l0).collect::<Vec<_>>()));
    let ma = Model::from_table_split(ta, &row_starts(&lists.iter().map(|l| &l.la).collect::<Vec<_>>()));
    let mb = Model::from_table_split(tb, &row_starts(&lists.iter().map(|l| &l.lb).collect::<Vec<_>>()));
    let index = |m: &Model| -> HashMap<u64, usize> { m.objects.iter().enumerate().map(|(i, o)| (o.at, i)).collect() };
    let (i0, ia, ib) = (index(&m0), index(&ma), index(&mb));
    let names = |m: &Model| -> HashMap<String, usize> { m.objects.iter().enumerate().map(|(i, o)| (o.name.clone(), i)).collect() };
    let (na_own, nb_own) = (names(&ma), names(&mb));
    let na: HashMap<&str, usize> = na_own.iter().map(|(k, v)| (k.as_str(), *v)).collect();
    let nb: HashMap<&str, usize> = nb_own.iter().map(|(k, v)| (k.as_str(), *v)).collect();
    let mut done = HashMap::new();
    let mut tail: Vec<Object> = Vec::new();
    // vanilla row offset -> the list it starts
    let mut list_at: HashMap<u64, usize> = HashMap::new();
    for (k, l) in lists.iter().enumerate() {
        list_at.insert(l.l0.start, k);
    }
    let mut objects: Vec<Object> = Vec::new();
    let mut skip_to = 0u64;
    let vanilla_labels: BTreeSet<String> = m0.objects.iter().filter(|o| o.labelled).map(|o| o.name.clone()).collect();
    for o in &m0.objects {
        if o.at < skip_to {
            continue;
        }
        let Some(&k) = list_at.get(&o.at) else {
            objects.push(o.clone());
            continue;
        };
        let lp = &lists[k];
        let (l0, la, lb) = (&lp.l0, &lp.la, &lp.lb);
        skip_to = l0.start + l0.stride * l0.count;
        let counters: Vec<u64> = v0.counter_fields(l0);
        let first_row = &m0.objects[i0[&l0.row_at(0)]];
        let starts: Vec<(u64, i64)> = counters
            .iter()
            .filter_map(|&c| {
                let v1 = get_u16(&m0.objects[i0[&l0.row_at(1)]], c)? as i64;
                let v0_ = get_u16(first_row, c)? as i64;
                Some((c, v0_ * 0x10000 + (v1 - v0_)))
            })
            .collect();
        // labels of this list's vanilla rows: free for a mod's version of the row unless the plan keeps the vanilla row itself
        let list_labels: BTreeSet<String> = (0..l0.count)
            .map(|x| &m0.objects[i0[&l0.row_at(x)]])
            .filter(|o| o.labelled)
            .map(|o| o.name.clone())
            .collect();
        let mut used: BTreeSet<String> = lp.plan.rows.iter().filter_map(|s| match *s {
            Source::Vanilla(x) => Some(&m0.objects[i0[&l0.row_at(x as u64)]]),
            _ => None,
        }).filter(|o| o.labelled).map(|o| o.name.clone()).collect();
        let mut rows: Vec<Object> = Vec::new();
        for src in &lp.plan.rows {
            let mut row = match *src {
                Source::Vanilla(x) => {
                    let mut r = m0.objects[i0[&l0.row_at(x as u64)]].clone();
                    if let Some(&(ya, yb)) = lp.plan.field_merges.get(&x) {
                        let v_row = r.clone();
                        let mut a_row = mod_row(&ma, &ia, &na, la.row_at(ya as u64), "A:", &mut done, &mut tail);
                        let b_row = mod_row(&mb, &ib, &nb, lb.row_at(yb as u64), "B:", &mut done, &mut tail);
                        overlay(&mut a_row, &b_row, &v_row, l0.stride);
                        a_row.name = v_row.name.clone();
                        a_row.labelled = v_row.labelled;
                        r = a_row;
                    }
                    r
                }
                Source::A(y) => mod_row(&ma, &ia, &na, la.row_at(y as u64), "A:", &mut done, &mut tail),
                Source::B(y) => mod_row(&mb, &ib, &nb, lb.row_at(y as u64), "B:", &mut done, &mut tail),
            };
            // a mod's row keeps its label unless another row of the merged table already has it (two labels of one name would be
            // ambiguous): a changed vanilla row keeps vanilla's label, and with both versions kept the first one has it
            if !matches!(src, Source::Vanilla(_)) && row.labelled {
                let plain = row.name.splitn(2, ':').nth(1).unwrap_or(&row.name).to_string();
                let elsewhere = vanilla_labels.contains(&plain) && !list_labels.contains(&plain);
                if elsewhere || !used.insert(plain.clone()) {
                    row.labelled = false;
                } else {
                    row.name = plain;
                }
            }
            rows.push(row);
        }
        for (i, row) in rows.iter_mut().enumerate() {
            for &(c, packed) in &starts {
                let (first, step) = (packed >> 16, (packed & 0xffff) as i16 as i64);
                set_u16(row, c, (first + step * i as i64) as u16);
            }
        }
        objects.extend(rows);
    }
    // what mod rows point to goes after vanilla's objects; references between mod rows of a list keep working by name
    objects.extend(tail);
    let merged = Model { extra: m0.extra, objects, alias_labels: m0.alias_labels.clone() };
    merged.to_table()
}

/// Shortest row list the merge looks at.
pub const MIN_ROWS: u64 = 4;

/// The row lists of three copies of a table, paired in order by row size.
pub fn paired_lists(v0: &View, va: &View, vb: &View) -> Vec<(RowList, RowList, RowList)> {
    let (l0, la, lb) = (v0.row_lists(MIN_ROWS), va.row_lists(MIN_ROWS), vb.row_lists(MIN_ROWS));
    let (mut ja, mut jb) = (0, 0);
    let mut out = Vec::new();
    for l in l0 {
        let fa = la[ja..].iter().position(|x| x.stride == l.stride);
        let fb = lb[jb..].iter().position(|x| x.stride == l.stride);
        let (Some(ka), Some(kb)) = (fa, fb) else { continue };
        out.push((l, la[ja + ka].clone(), lb[jb + kb].clone()));
        ja += ka + 1;
        jb += kb + 1;
    }
    out
}

/// One conflict of a two-way merge, as the player sees it.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ConflictNote {
    /// The vanilla row's name and number in its list.
    pub row: String,
    pub index: usize,
    /// "both changed field(s) 0x118" or "A deleted it, B changed it".
    pub what: String,
    /// The pick applied, or None when it was left to the default (A's version, or the change over a delete).
    pub picked: Option<Pick>,
}

#[derive(Debug, Default)]
pub struct MergeResult {
    pub lists: usize,
    pub rows_from_a: usize,
    pub rows_from_b: usize,
    pub agreed: usize,
    pub field_merges: usize,
    pub duplicates: usize,
    pub moved: usize,
    pub conflicts: Vec<ConflictNote>,
}

/// Merges two mods' copies of one table against vanilla. `pick` answers a conflict by (row name, row number); None keeps the
/// default. Lists no mod changed stay as vanilla has them.
pub fn merge_two(t0: &Table, ta: &Table, tb: &Table, pick: &dyn Fn(&str, usize) -> Option<Pick>) -> (Table, MergeResult) {
    let (v0, va, vb) = (View::new(t0), View::new(ta), View::new(tb));
    let pairs = paired_lists(&v0, &va, &vb);
    let mut r = MergeResult::default();
    let mut plans: Vec<Plan> = Vec::new();
    for (l0, la, lb) in &pairs {
        let mut p = plan(&v0, l0, &va, la, &vb, lb);
        let lists = Lists { v0: &v0, l0, va: &va, la, vb: &vb, lb };
        for c in p.conflicts.clone() {
            let (x, what) = match &c {
                Conflict::SameField(x, f) => (*x, format!("both changed field(s) {}", f.iter().map(|k| format!("0x{k:x}")).collect::<Vec<_>>().join(", "))),
                Conflict::ChangedDeleted(x, who) => (*x, format!("{who} deleted it, {} changed it", if *who == 'A' { 'B' } else { 'A' })),
            };
            let name = v0.row_name(l0.row_at(x as u64), l0.stride);
            let w = pick(&name, x);
            if let Some(w) = w {
                p.resolve(x, w, &lists);
            }
            r.conflicts.push(ConflictNote { row: name, index: x, what, picked: w });
        }
        r.rows_from_a += p.rows.iter().filter(|s| matches!(s, Source::A(_))).count();
        r.rows_from_b += p.rows.iter().filter(|s| matches!(s, Source::B(_))).count();
        r.agreed += p.agreed;
        r.field_merges += p.field_merges.len();
        r.duplicates += p.duplicates;
        r.moved += p.moved.len();
        plans.push(p);
    }
    let lists: Vec<ListPlan> = pairs
        .iter()
        .zip(&plans)
        .filter(|(_, p)| p.rows.iter().any(|s| !matches!(s, Source::Vanilla(_))) || !p.field_merges.is_empty())
        .map(|((l0, la, lb), p)| ListPlan { l0: l0.clone(), la: la.clone(), lb: lb.clone(), plan: p })
        .collect();
    r.lists = lists.len();
    (merge_tables(t0, ta, tb, &lists), r)
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::merge3::plan;
    use crate::rows::tests::row_table;

    fn names(t: &Table) -> Vec<String> {
        let v = View::new(t);
        let l = v.row_list_at(0, 4).unwrap();
        (0..l.count).map(|i| v.row_name(l.row_at(i), l.stride)).collect()
    }

    #[test]
    fn merged_table_has_both_mods_rows_in_plan_order() {
        let base = row_table(&[(1, "A", 7), (2, "B", 3), (3, "C", 9), (4, "D", 1), (5, "E", 4)]);
        let a = row_table(&[(1, "A", 7), (2, "B", 3), (9, "NA", 5), (3, "C", 9), (4, "D", 2), (5, "E", 4)]);
        let b = row_table(&[(1, "A", 7), (2, "B", 8), (3, "C", 9), (4, "D", 1), (8, "NB", 6), (5, "E", 4)]);
        let (v0, va, vb) = (View::new(&base), View::new(&a), View::new(&b));
        let (l0, la, lb) = (v0.row_list_at(0, 4).unwrap(), va.row_list_at(0, 4).unwrap(), vb.row_list_at(0, 4).unwrap());
        let p = plan(&v0, &l0, &va, &la, &vb, &lb);
        let out = merge_tables(&base, &a, &b, &[ListPlan { l0, la, lb, plan: &p }]);
        let back = Table::read(&out.write()).unwrap();
        assert_eq!(names(&back), ["A", "B", "NA", "C", "D", "NB", "E"]);
        // B's change to B's value and A's change to D's value are both in
        let v = View::new(&back);
        let l = v.row_list_at(0, 4).unwrap();
        let val = |i: u64| u64::from_le_bytes(back.data[(l.row_at(i) + 16) as usize..(l.row_at(i) + 24) as usize].try_into().unwrap());
        assert_eq!((val(1), val(4)), (8, 2));
    }
}
