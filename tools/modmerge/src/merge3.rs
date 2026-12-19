//! Three-way comparison of one row list: the dump's copy (vanilla) and two mods' copies.
//!
//! Each mod is first compared with vanilla (rows.rs), so rows neither touched drop out. What is left is each mod's own changes:
//! rows it changed or deleted (named by the vanilla row) and rows it added (placed after a vanilla row). Those are then set
//! against each other:
//! - both changed one vanilla row: the same way is no conflict; different 8-byte fields merge field by field; the same field
//!   changed two ways is a conflict the player decides (which mod wins);
//! - one changed a row the other deleted: a conflict;
//! - both added rows after the same vanilla row: both are kept, the first mod's first. A mod's added rows that would land inside
//!   a group of rows that is not theirs (rows for one class, say) are moved down past the end of that group, because in tables
//!   like AssetTable the lower row of two matching ones wins.
//!
//! A row's group is the first string its first sub-record leads to (AssetTable: the class id at the start of a row's
//! conditions); neighbouring rows are in one group when one key starts with the other (a class and its dismounted variant).

use std::collections::BTreeMap;

use crate::rows::{diff, pair_block, Edit, RowList, View};

/// One side's changes to a vanilla list.
#[derive(Debug, Default, Clone)]
pub struct Side {
    /// vanilla row -> the mod's row that replaces it (changed rows only)
    pub changed: BTreeMap<usize, usize>,
    pub deleted: Vec<usize>,
    /// vanilla row it follows (None = the list's start) -> the mod's added rows there, in order
    pub added: BTreeMap<Option<usize>, Vec<usize>>,
}

fn row_keys(v: &View, l: &RowList, skip: &[u64]) -> Vec<u64> {
    (0..l.count).map(|i| v.row_hash(l.row_at(i), l.stride, 2, skip)).collect()
}

/// A mod's changes against vanilla. A delete next to an insert of a row with the same name is a change.
pub fn side(vb: &View, lb: &RowList, vm: &View, lm: &RowList, skip: &[u64]) -> Side {
    let edits = diff(&row_keys(vb, lb, skip), &row_keys(vm, lm, skip));
    let mut s = Side::default();
    let mut last: Option<usize> = None;
    let mut i = 0;
    while i < edits.len() {
        if let Edit::Same(x, _) = edits[i] {
            last = Some(x);
            i += 1;
            continue;
        }
        let (mut dels, mut ins) = (Vec::new(), Vec::new());
        while i < edits.len() && !matches!(edits[i], Edit::Same(..)) {
            match edits[i] {
                Edit::Delete(x) => dels.push(x),
                Edit::Insert(y) => ins.push(y),
                _ => {}
            }
            i += 1;
        }
        let anchor = last;
        let (pairs, left_dels, left_ins) = pair_block(vb, lb, vm, lm, &dels, &ins);
        for &(x, y) in &pairs {
            s.changed.insert(x, y);
        }
        s.deleted.extend(left_dels.iter().copied());
        // an added row follows the last vanilla row before it in the mod's order (a changed or deleted row of the block counts)
        for &y in &left_ins {
            let mut cur = anchor;
            for &(x, py) in &pairs {
                if py < y {
                    cur = Some(cur.map_or(x, |c| c.max(x)));
                }
            }
            for &x in &left_dels {
                // a deleted row sat before this insert when fewer mod rows than its offset in the block come before y
                if cur.map_or(true, |c| x > c) && (x - anchor.map_or(0, |a| a + 1)) <= ins.iter().filter(|&&q| q < y).count() {
                    cur = Some(x);
                }
            }
            s.added.entry(cur).or_default().push(y);
        }
        if let Some(&x) = dels.iter().max() {
            last = Some(x);
        }
    }
    s
}

/// The first string a row's first sub-record leads to (depth-first, three levels down): the row's group key.
pub fn group_key(v: &View, at: u64, len: u64) -> Option<String> {
    fn walk(v: &View, at: u64, end: u64, depth: u32) -> Option<String> {
        for &s in v.slots.range(at..end) {
            let p = v.t.pointer_value(s);
            if let Some(st) = v.string(p) {
                if depth < 3 && !st.is_empty() {
                    return Some(st.to_string());
                }
            } else if depth > 0 && p < v.t.data.len() as u64 {
                if let Some(k) = walk(v, p, v.object_end(p), depth - 1) {
                    return Some(k);
                }
            }
        }
        None
    }
    // the first pointer of the row that leads to a sub-record (not straight to a string)
    for &s in v.slots.range(at..at + len) {
        let p = v.t.pointer_value(s);
        if v.string(p).is_none() && p < v.t.data.len() as u64 {
            return walk(v, p, v.object_end(p), 2);
        }
    }
    None
}

pub fn same_group(a: &Option<String>, b: &Option<String>) -> bool {
    match (a, b) {
        (Some(x), Some(y)) => {
            let (s, l) = if x.len() <= y.len() { (x, y) } else { (y, x) };
            s.len() >= 4 && l.starts_with(s.as_str())
        }
        _ => false,
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum Source {
    Vanilla(usize),
    A(usize),
    B(usize),
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum Conflict {
    /// Both mods changed this vanilla row and the same field two ways: (vanilla row, field offsets).
    SameField(usize, Vec<u64>),
    /// One mod changed the row, the other deleted it: (vanilla row, which mod deleted it: 'A' or 'B').
    ChangedDeleted(usize, char),
}

#[derive(Debug, Default)]
pub struct Plan {
    /// The merged list, row by row. A vanilla row both mods changed in different fields appears as `Vanilla` with its index in
    /// `field_merges`.
    pub rows: Vec<Source>,
    /// vanilla row -> (A's row, B's row): changed by both in different fields, merged field by field.
    pub field_merges: BTreeMap<usize, (usize, usize)>,
    pub conflicts: Vec<Conflict>,
    /// B's added rows moved down out of another group: (vanilla row they followed, vanilla row they follow now, group they left).
    pub moved: Vec<(Option<usize>, Option<usize>, String)>,
    /// Rows both mods changed the same way (kept once).
    pub agreed: usize,
    /// Rows both mods added (B's copies left out).
    pub duplicates: usize,
    /// For each conflict's vanilla row: (A's row, B's row), None where that mod deleted it. `resolve` uses it.
    pub sides: BTreeMap<usize, (Option<usize>, Option<usize>)>,
}

/// The player's answer to one conflict.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Pick {
    /// The first mod's version (or its delete).
    A,
    /// The second mod's version (or its delete).
    B,
    /// Both versions: B's row becomes a new row below A's, past the end of the group A's row is in (in AssetTable the lower of
    /// two matching rows wins, so a row dropped inside another class's block would take over part of it). Where one mod deleted
    /// the row, the changed version is kept.
    Both,
}

/// The three copies of one list, for finding a merged row's group.
pub struct Lists<'a, 'b> {
    pub v0: &'a View<'b>,
    pub l0: &'a RowList,
    pub va: &'a View<'b>,
    pub la: &'a RowList,
    pub vb: &'a View<'b>,
    pub lb: &'a RowList,
}

impl Lists<'_, '_> {
    fn group(&self, s: &Source) -> Option<String> {
        match *s {
            Source::Vanilla(i) => group_key(self.v0, self.l0.row_at(i as u64), self.l0.stride),
            Source::A(y) => group_key(self.va, self.la.row_at(y as u64), self.la.stride),
            Source::B(y) => group_key(self.vb, self.lb.row_at(y as u64), self.lb.stride),
        }
    }
}

impl Plan {
    /// Applies the player's pick for the conflict on vanilla row `x`. False when `x` has no conflict.
    pub fn resolve(&mut self, x: usize, pick: Pick, l: &Lists) -> bool {
        let Some(&(ya, yb)) = self.sides.get(&x) else { return false };
        // the row plan() placed for this conflict: A's version, or B's where A deleted the row
        let placed = match ya {
            Some(y) => Source::A(y),
            None => Source::B(yb.expect("a conflict has at least one changed side")),
        };
        let Some(pos) = self.rows.iter().position(|r| *r == placed) else { return false };
        let want = |side: Option<usize>, mk: fn(usize) -> Source| side.map(mk);
        match pick {
            Pick::A | Pick::B => {
                let v = if pick == Pick::A { want(ya, Source::A) } else { want(yb, Source::B) };
                match v {
                    Some(r) => self.rows[pos] = r,
                    None => {
                        self.rows.remove(pos);
                    }
                }
            }
            Pick::Both => {
                if let (Some(_), Some(b)) = (ya, yb) {
                    let g = l.group(&self.rows[pos]);
                    let mut end = pos;
                    while end + 1 < self.rows.len() && same_group(&g, &l.group(&self.rows[end + 1])) {
                        end += 1;
                    }
                    self.rows.insert(end + 1, Source::B(b));
                }
            }
        }
        self.conflicts.retain(|c| match c {
            Conflict::SameField(r, _) | Conflict::ChangedDeleted(r, _) => *r != x,
        });
        self.sides.remove(&x);
        true
    }
}

/// 8-byte fields of a row that differ (a pointer field by what it points to).
fn changed_fields(va: &View, ra: u64, vb: &View, rb: u64, stride: u64, skip: &[u64]) -> Vec<u64> {
    (0..stride / 8)
        .map(|f| f * 8)
        .filter(|&k| {
            let sk: Vec<u64> = skip.iter().filter(|&&s| s >= k && s < k + 8).map(|&s| s - k).collect();
            va.row_hash(ra + k, 8, 2, &sk) != vb.row_hash(rb + k, 8, 2, &sk)
        })
        .collect()
}

/// Plans the merge of one list. `a` wins conflicts unless the player says otherwise (the caller applies their choices).
pub fn plan(v0: &View, l0: &RowList, va: &View, la: &RowList, vb: &View, lb: &RowList) -> Plan {
    let mut skip = v0.counter_fields(l0);
    for k in va.counter_fields(la).into_iter().chain(vb.counter_fields(lb)) {
        if !skip.contains(&k) {
            skip.push(k);
        }
    }
    skip.sort();
    let sa = side(v0, l0, va, la, &skip);
    let sb = side(v0, l0, vb, lb, &skip);
    let mut p = Plan::default();
    let stride = l0.stride;
    let groups: Vec<Option<String>> = (0..l0.count).map(|i| group_key(v0, l0.row_at(i), stride)).collect();
    // B's added blocks: move each out of a group that isn't theirs
    let mut b_added: BTreeMap<Option<usize>, Vec<usize>> = BTreeMap::new();
    for (&anchor, rows) in &sb.added {
        let my = group_key(vb, lb.row_at(rows[0] as u64), stride);
        let rows = rows.clone();
        let mut at = anchor;
        if let Some(a) = anchor {
            let here = &groups[a];
            let inside = a + 1 < groups.len() && same_group(here, &groups[a + 1]);
            if inside && !same_group(here, &my) {
                let mut end = a + 1;
                while end + 1 < groups.len() && same_group(here, &groups[end + 1]) {
                    end += 1;
                }
                at = Some(end);
                p.moved.push((anchor, at, here.clone().unwrap_or_default()));
            }
        }
        // rows B adds that A adds too (a mod built on the other) are kept once
        let a_same: Vec<u64> = sa.added.values().flatten().map(|&y| va.row_hash(la.row_at(y as u64), stride, 2, &skip)).collect();
        let mine: Vec<usize> = rows.iter().copied().filter(|&y| !a_same.contains(&vb.row_hash(lb.row_at(y as u64), stride, 2, &skip))).collect();
        p.duplicates += rows.len() - mine.len();
        if !mine.is_empty() {
            b_added.entry(at).or_default().extend(mine);
        }
    }
    let emit_added = |p: &mut Plan, anchor: Option<usize>| {
        if let Some(rows) = sa.added.get(&anchor) {
            p.rows.extend(rows.iter().map(|&y| Source::A(y)));
        }
        if let Some(rows) = b_added.get(&anchor) {
            p.rows.extend(rows.iter().map(|&y| Source::B(y)));
        }
    };
    emit_added(&mut p, None);
    for x in 0..l0.count as usize {
        let (ca, cb) = (sa.changed.get(&x), sb.changed.get(&x));
        let (da, db) = (sa.deleted.contains(&x), sb.deleted.contains(&x));
        match (ca, cb) {
            (Some(&ya), Some(&yb)) => {
                let fa = changed_fields(v0, l0.row_at(x as u64), va, la.row_at(ya as u64), stride, &skip);
                let fb = changed_fields(v0, l0.row_at(x as u64), vb, lb.row_at(yb as u64), stride, &skip);
                let both: Vec<u64> = fa.iter().copied().filter(|k| fb.contains(k)).collect();
                let differ: Vec<u64> = both
                    .into_iter()
                    .filter(|&k| changed_fields(va, la.row_at(ya as u64) + k, vb, lb.row_at(yb as u64) + k, 8, &[]).len() > 0)
                    .collect();
                if fa == fb && differ.is_empty() {
                    p.agreed += 1;
                    p.rows.push(Source::A(ya));
                } else if differ.is_empty() {
                    p.field_merges.insert(x, (ya, yb));
                    p.rows.push(Source::Vanilla(x));
                } else {
                    p.conflicts.push(Conflict::SameField(x, differ));
                    p.sides.insert(x, (Some(ya), Some(yb)));
                    p.rows.push(Source::A(ya));
                }
            }
            (Some(&ya), None) => {
                if db {
                    p.conflicts.push(Conflict::ChangedDeleted(x, 'B'));
                    p.sides.insert(x, (Some(ya), None));
                }
                p.rows.push(Source::A(ya));
            }
            (None, Some(&yb)) => {
                if da {
                    p.conflicts.push(Conflict::ChangedDeleted(x, 'A'));
                    p.sides.insert(x, (None, Some(yb)));
                }
                p.rows.push(Source::B(yb));
            }
            (None, None) => {
                if !da && !db {
                    p.rows.push(Source::Vanilla(x));
                }
            }
        }
        emit_added(&mut p, Some(x));
    }
    p
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::rows::tests::row_table;

    fn lists<'a>(v: &View<'a>) -> RowList {
        v.row_list_at(0, 4).unwrap()
    }

    #[test]
    fn separate_edits_and_inserts_both_kept() {
        let base = row_table(&[(1, "A", 7), (2, "B", 3), (3, "C", 9), (4, "D", 1), (5, "E", 4)]);
        let a = row_table(&[(1, "A", 7), (2, "B", 3), (9, "NA", 5), (3, "C", 9), (4, "D", 2), (5, "E", 4)]);
        let b = row_table(&[(1, "A", 7), (2, "B", 8), (3, "C", 9), (4, "D", 1), (8, "NB", 6), (5, "E", 4)]);
        let (v0, va, vb) = (View::new(&base), View::new(&a), View::new(&b));
        let p = plan(&v0, &lists(&v0), &va, &lists(&va), &vb, &lists(&vb));
        assert!(p.conflicts.is_empty(), "{:?}", p.conflicts);
        assert_eq!(p.rows, vec![Source::Vanilla(0), Source::B(1), Source::A(2), Source::Vanilla(2), Source::A(4), Source::B(4), Source::Vanilla(4)]);
    }

    #[test]
    fn rows_both_add_are_kept_once() {
        let base = row_table(&[(1, "A", 7), (2, "B", 3), (3, "C", 9), (4, "D", 1)]);
        let a = row_table(&[(1, "A", 7), (2, "B", 3), (9, "N", 5), (3, "C", 9), (4, "D", 1)]);
        let b = row_table(&[(1, "A", 7), (2, "B", 3), (9, "N", 5), (8, "M", 2), (3, "C", 9), (4, "D", 1)]);
        let (v0, va, vb) = (View::new(&base), View::new(&a), View::new(&b));
        let p = plan(&v0, &lists(&v0), &va, &lists(&va), &vb, &lists(&vb));
        assert_eq!(p.duplicates, 1);
        assert_eq!(p.rows, vec![Source::Vanilla(0), Source::Vanilla(1), Source::A(2), Source::B(3), Source::Vanilla(2), Source::Vanilla(3)]);
    }

    #[test]
    fn same_field_two_ways_is_a_conflict_and_same_way_is_not() {
        let base = row_table(&[(1, "A", 7), (2, "B", 3), (3, "C", 9), (4, "D", 1)]);
        let a = row_table(&[(1, "A", 7), (2, "B", 5), (3, "C", 6), (4, "D", 1)]);
        let b = row_table(&[(1, "A", 7), (2, "B", 4), (3, "C", 6), (4, "D", 1)]);
        let (v0, va, vb) = (View::new(&base), View::new(&a), View::new(&b));
        let p = plan(&v0, &lists(&v0), &va, &lists(&va), &vb, &lists(&vb));
        assert_eq!(p.conflicts, vec![Conflict::SameField(1, vec![16])]);
        assert_eq!(p.agreed, 1);
    }

    /// Rows of 32 bytes: id, pointer to a sub-record whose first field points at the group string, a value, zero.
    fn grouped_table(rows: &[(u64, &str, u64)]) -> crate::table::Table {
        use crate::table::{Label, Table};
        let n = rows.len() as u64;
        let data_len = n * 32 + n * 16 + 16;
        let n_ptr = 2 * n + 1;
        let pool = data_len + n_ptr * 8 + 8;
        let mut names = b"ROOT\0".to_vec();
        let (mut data, mut subs, mut pointers) = (Vec::new(), Vec::new(), Vec::new());
        for (i, (id, group, val)) in rows.iter().enumerate() {
            data.extend_from_slice(&id.to_le_bytes());
            pointers.push(data.len() as u64);
            data.extend_from_slice(&(n * 32 + i as u64 * 16).to_le_bytes());
            data.extend_from_slice(&val.to_le_bytes());
            data.extend_from_slice(&0u64.to_le_bytes());
            pointers.push(n * 32 + i as u64 * 16);
            subs.extend_from_slice(&(pool + names.len() as u64).to_le_bytes());
            subs.extend_from_slice(&id.to_le_bytes());
            names.extend_from_slice(group.as_bytes());
            names.push(0);
        }
        data.extend_from_slice(&subs);
        data.extend_from_slice(&n.to_le_bytes());
        pointers.push(data.len() as u64);
        data.extend_from_slice(&0u64.to_le_bytes());
        let labels = vec![Label { at: (data_len - 16) as u32, name: "ROOT".into() }];
        let mut offs = std::collections::HashMap::new();
        offs.insert("ROOT", 0u64);
        let t = Table::with_names([0; 16], data, pointers, labels, names, &offs);
        Table::read(&t.write()).unwrap()
    }

    #[test]
    fn rows_added_inside_another_class_block_move_past_its_end() {
        let v = [(1, "JID_Knight", 1), (2, "JID_Knight", 2), (3, "JID_KnightDismount", 3), (4, "JID_Mage", 4), (5, "JID_Mage", 5)];
        let base = grouped_table(&v);
        // A adds its class after the first Knight row (its author's choice); B adds another class at the same place
        let a = grouped_table(&[v[0], (10, "JID_Pegasus", 10), (11, "JID_Pegasus", 11), v[1], v[2], v[3], v[4]]);
        let b = grouped_table(&[v[0], (20, "JID_Wyvern", 20), v[1], v[2], v[3], v[4]]);
        // C adds a row to the Knight block itself: stays where its author put it
        let c = grouped_table(&[v[0], (30, "JID_Knight", 30), v[1], v[2], v[3], v[4]]);
        let (v0, va, vb, vc) = (View::new(&base), View::new(&a), View::new(&b), View::new(&c));
        let l = |v: &View| v.row_list_at(0, 4).unwrap();
        assert_eq!(group_key(&v0, 0, 32).as_deref(), Some("JID_Knight"));
        let p = plan(&v0, &l(&v0), &va, &l(&va), &vb, &l(&vb));
        assert!(p.conflicts.is_empty(), "{:?}", p.conflicts);
        // B's row lands after the whole Knight block (dismount row included), not between A's rows and the Knight rows
        assert_eq!(p.rows, vec![Source::Vanilla(0), Source::A(1), Source::A(2), Source::Vanilla(1), Source::Vanilla(2), Source::B(1), Source::Vanilla(3), Source::Vanilla(4)]);
        assert_eq!(p.moved, vec![(Some(0), Some(2), "JID_Knight".to_string())]);
        let p = plan(&v0, &l(&v0), &va, &l(&va), &vc, &l(&vc));
        assert!(p.moved.is_empty());
        assert_eq!(&p.rows[..4], &[Source::Vanilla(0), Source::A(1), Source::A(2), Source::B(1)]);
    }


    #[test]
    fn picks_a_b_or_both_and_both_goes_below_the_class_block() {
        let v = [(1, "JID_Knight", 1), (2, "JID_Knight", 2), (3, "JID_KnightDismount", 3), (4, "JID_Mage", 4), (5, "JID_Mage", 5)];
        let base = grouped_table(&v);
        // both change the first Knight row's value two ways
        let a = grouped_table(&[(1, "JID_Knight", 100), v[1], v[2], v[3], v[4]]);
        let b = grouped_table(&[(1, "JID_Knight", 200), v[1], v[2], v[3], v[4]]);
        let (v0, va, vb) = (View::new(&base), View::new(&a), View::new(&b));
        let (l0, la, lb) = (v0.row_list_at(0, 4).unwrap(), va.row_list_at(0, 4).unwrap(), vb.row_list_at(0, 4).unwrap());
        let l = Lists { v0: &v0, l0: &l0, va: &va, la: &la, vb: &vb, lb: &lb };
        let fresh = || plan(&v0, &l0, &va, &la, &vb, &lb);
        let p = fresh();
        assert_eq!(p.conflicts, vec![Conflict::SameField(0, vec![16])]);
        let mut pa = fresh();
        assert!(pa.resolve(0, Pick::A, &l));
        assert!(pa.conflicts.is_empty());
        assert_eq!(pa.rows[0], Source::A(0));
        let mut pb = fresh();
        pb.resolve(0, Pick::B, &l);
        assert_eq!(pb.rows[0], Source::B(0));
        let mut both = fresh();
        both.resolve(0, Pick::Both, &l);
        assert_eq!(both.rows, vec![Source::A(0), Source::Vanilla(1), Source::Vanilla(2), Source::B(0), Source::Vanilla(3), Source::Vanilla(4)]);
        assert!(!both.resolve(3, Pick::A, &l));
    }

}
