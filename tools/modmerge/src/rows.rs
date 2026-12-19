//! Row lists inside a table, and a line-by-line diff of two copies of one.
//!
//! Most tables keep their records as one list of fixed-size rows (AssetTable: 0x180-byte rows), each row holding pointers at the
//! same places (its name, its strings, its sub-lists). A mod that adds rows moves every later row, so comparing by position
//! would call everything after the insert changed. Here a list is found from the pointer layout alone (no per-table schema):
//! starting at a place a pointer points to, the step P is the one at which the rows' pointer slots line up, and the list runs as
//! long as each row keeps the slots every row has. Rows are then compared as lines of text are: by content (strings by their
//! text, sub-lists by what they hold), with a shortest-edit diff (Myers, "An O(ND) Difference Algorithm", 1986).

use std::collections::hash_map::DefaultHasher;
use std::collections::BTreeSet;
use std::hash::{Hash, Hasher};

use crate::table::Table;

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct RowList {
    /// Data offset of the first row.
    pub start: u64,
    pub stride: u64,
    pub count: u64,
}

impl RowList {
    pub fn row_at(&self, i: u64) -> u64 {
        self.start + i * self.stride
    }
}

/// Facts about a table the row code needs: pointer slots, which values are strings, object starts.
pub struct View<'a> {
    pub t: &'a Table,
    pub slots: BTreeSet<u64>,
    /// Data offsets something points to or a label names (where objects start).
    pub starts: BTreeSet<u64>,
    /// Data offsets pointers point to (labels not counted).
    pub targets: BTreeSet<u64>,
    /// Arrays with a count header (Table::arrays): first element -> length in bytes.
    pub arrays: std::collections::BTreeMap<u64, u64>,
    pool: u64,
    names: Vec<u8>,
}

impl<'a> View<'a> {
    pub fn new(t: &'a Table) -> View<'a> {
        let slots: BTreeSet<u64> = t.pointers.iter().copied().collect();
        let data_len = t.data.len() as u64;
        let mut targets = BTreeSet::new();
        for &s in &slots {
            let v = t.pointer_value(s);
            if v < data_len {
                targets.insert(v);
            }
        }
        let mut starts = targets.clone();
        for l in &t.labels {
            starts.insert(l.at as u64);
        }
        let pool = (t.data.len() + t.pointers.len() * 8 + t.labels.len() * 8) as u64;
        View { t, slots, starts, targets, arrays: t.arrays(), pool, names: t.names_block().into_owned() }
    }

    /// The string a pointer value points to, when it points into the name block.
    pub fn string(&self, v: u64) -> Option<&str> {
        let o = v.checked_sub(self.pool)? as usize;
        let rest = self.names.get(o..)?;
        let end = rest.iter().position(|&c| c == 0)?;
        std::str::from_utf8(&rest[..end]).ok()
    }

    fn data_len(&self) -> u64 {
        self.t.data.len() as u64
    }

    /// Where the object starting at `at` ends: the next object start (or the end of the data).
    /// An array with a count header ends after its last element, whatever follows it.
    pub fn object_end(&self, at: u64) -> u64 {
        if let Some(&len) = self.arrays.get(&at) {
            return at + len;
        }
        self.starts.range(at + 1..).next().copied().unwrap_or(self.data_len())
    }

    pub fn slot_pattern(&self, at: u64, len: u64) -> Vec<u64> {
        self.slots.range(at..at + len).map(|s| s - at).collect()
    }

    /// A row list starting at `at`, if there is one with at least `min_rows` rows.
    ///
    /// The row size is the smallest step at which the first rows' pointer slots look alike (mean Jaccard similarity of each
    /// sampled row's slots to the first row's at least 0.6: rows may leave an optional pointer empty, so they need not be equal).
    /// The list then runs while each row keeps the slots all sampled rows share and nothing outside points into the middle of a
    /// row or at a later row (a sub-list another record owns starts there; labels don't end it: the game labels many rows).
    pub fn row_list_at(&self, at: u64, min_rows: u64) -> Option<RowList> {
        const SAMPLE: u64 = 16;
        let data_len = self.data_len();
        let mut near = self.slots.range(at..at + 0x1000 + 8);
        let &s0 = near.next()?;
        if s0 - at >= 0x1000 {
            return None;
        }
        let strides: BTreeSet<u64> = near.map(|s| s - s0).filter(|&d| d >= 16 && d <= 0x1000 && d % 8 == 0).collect();
        let row_ok = |r: u64, stride: u64, first: bool| -> bool {
            r + stride <= data_len && (first || !self.targets.contains(&r)) && self.targets.range(r + 1..r + stride).next().is_none()
        };
        for stride in strides {
            if at + stride * min_rows > data_len {
                break;
            }
            // cheap test first: the first row's first pointer recurs in each of the first rows
            let lead = s0 - at;
            if !(1..min_rows).all(|i| self.slots.contains(&(at + i * stride + lead))) {
                continue;
            }
            let n = (0..SAMPLE).take_while(|&i| row_ok(at + i * stride, stride, i == 0)).count() as u64;
            if n < min_rows {
                continue;
            }
            let pats: Vec<BTreeSet<u64>> = (0..n).map(|i| self.slot_pattern(at + i * stride, stride).into_iter().collect()).collect();
            let common: BTreeSet<u64> = pats.iter().skip(1).fold(pats[0].clone(), |acc, p| acc.intersection(p).copied().collect());
            if common.is_empty() {
                continue;
            }
            let jac: f64 = pats
                .iter()
                .skip(1)
                .map(|p| {
                    let i = p.intersection(&pats[0]).count() as f64;
                    let u = p.union(&pats[0]).count() as f64;
                    if u == 0.0 { 1.0 } else { i / u }
                })
                .sum::<f64>()
                / (n - 1) as f64;
            if jac < 0.6 {
                continue;
            }
            // a row may leave optional pointers empty (the game's group header rows hold only a name) or use one the sampled
            // rows don't, but most of its slots are where the sampled rows have theirs
            let union: BTreeSet<u64> = pats.iter().flatten().copied().collect();
            let mut count = 0u64;
            while row_ok(at + count * stride, stride, count == 0) {
                let r = at + count * stride;
                let pat = self.slot_pattern(r, stride);
                if pat.is_empty() || pat.iter().filter(|p| union.contains(p)).count() * 2 < pat.len() {
                    break;
                }
                count += 1;
            }
            if count >= min_rows {
                return Some(RowList { start: at, stride, count });
            }
        }
        None
    }

    /// A row list found by its row numbers: a 2-byte field that goes up by one from row to row (AssetTable's rows carry their
    /// own number, and many of its rows hold no pointer at all, so their pointers alone can't show where rows begin). The list runs
    /// while the number keeps counting. The number is looked for in a row's first 0x40 bytes (where tables keep it).
    pub fn counted_list_at(&self, at: u64, min_rows: u64) -> Option<RowList> {
        let data_len = self.data_len();
        let u16_at = |o: u64| -> Option<i64> {
            let o = o as usize;
            self.t.data.get(o..o + 2).map(|b| u16::from_le_bytes([b[0], b[1]]) as i64)
        };
        let mut stride = 16u64;
        while stride <= 0x1000 && at + stride * min_rows <= data_len {
            let mut k = 0u64;
            while k + 2 <= stride.min(0x40) {
                if !self.slots.contains(&(at + (k & !7))) {
                    if let Some(v0) = u16_at(at + k) {
                        if (1..min_rows).all(|i| u16_at(at + i * stride + k) == Some(v0 + i as i64)) {
                            let mut count = min_rows;
                            while at + (count + 1) * stride <= data_len
                                && u16_at(at + count * stride + k) == Some(v0 + count as i64)
                                && self.targets.range(at + count * stride + 1..at + (count + 1) * stride).next().is_none()
                            {
                                count += 1;
                            }
                            return Some(RowList { start: at, stride, count });
                        }
                    }
                }
                k += 2;
            }
            stride += 8;
        }
        None
    }

    /// Every row list in the table with at least `min_rows` rows. First the lists the table's labelled records point to that
    /// number their rows (counted_list_at), then lists found by their pointer layout in what is left.
    pub fn row_lists(&self, min_rows: u64) -> Vec<RowList> {
        let mut out: Vec<RowList> = Vec::new();
        let labelled: BTreeSet<u64> = self.t.labels.iter().map(|l| l.at as u64).collect();
        let mut roots: BTreeSet<u64> = BTreeSet::new();
        for &l in &labelled {
            let e = self.object_end(l);
            for &s in self.slots.range(l..e) {
                let v = self.t.pointer_value(s);
                if v < self.data_len() && !labelled.contains(&v) {
                    roots.insert(v);
                }
            }
        }
        for &r in &roots {
            if out.iter().any(|l| r >= l.start && r < l.start + l.stride * l.count) {
                continue;
            }
            if let Some(l) = self.counted_list_at(r, 8.max(min_rows)) {
                out.push(l);
            }
        }
        out.sort_by_key(|l| l.start);
        let inside = |s: u64, out: &[RowList]| out.iter().any(|l| s >= l.start && s < l.start + l.stride * l.count);
        let mut more: Vec<RowList> = Vec::new();
        let mut covered_to = 0u64;
        for &s in &self.starts {
            if s < covered_to || inside(s, &out) {
                continue;
            }
            if let Some(mut r) = self.row_list_at(s, min_rows) {
                // stop at a counted list
                if let Some(next) = out.iter().find(|l| l.start > r.start && l.start < r.start + r.stride * r.count) {
                    r.count = (next.start - r.start) / r.stride;
                }
                if r.count >= min_rows {
                    covered_to = r.start + r.stride * r.count;
                    more.push(r);
                }
            }
        }
        out.extend(more);
        out.sort_by_key(|l| l.start);
        out
    }

    /// A row's content as a hash: its bytes, with each pointer replaced by what it points to (a string's text, or the content of
    /// the object, `depth` levels down), so the same row hashes the same wherever each copy put its strings and sub-lists.
    pub fn content_hash(&self, at: u64, len: u64, depth: u32) -> u64 {
        self.row_hash(at, len, depth, &[])
    }

    /// As content_hash, leaving out the 2-byte fields at the row offsets in `skip` (counters: see counter_fields).
    pub fn row_hash(&self, at: u64, len: u64, depth: u32, skip: &[u64]) -> u64 {
        let mut h = DefaultHasher::new();
        self.hash_into_skip(at, len, depth, skip, &mut h);
        h.finish()
    }

    fn hash_into_skip(&self, at: u64, len: u64, depth: u32, skip: &[u64], h: &mut DefaultHasher) {
        if skip.is_empty() {
            return self.hash_into(at, len, depth, h);
        }
        let mut start = at;
        for &k in skip {
            let f = at + k;
            if f >= start && f + 2 <= at + len {
                self.hash_into(start, f - start, depth, h);
                start = f + 2;
            }
        }
        self.hash_into(start, at + len - start, depth, h);
    }

    /// The 2-byte fields of a row list that count along it (each row's value is the previous row's plus the same step, for
    /// nearly every row): row numbers and the like, which a mod that inserts rows changes in every later row (AssetTable keeps
    /// two such numbers per row). They are left out of row comparisons and given back in order when rows are written. Only
    /// steps of 1 or 2 over at least 8 rows count, so a data column that happens to grow evenly (10, 20, 30) stays a column.
    pub fn counter_fields(&self, l: &RowList) -> Vec<u64> {
        if l.count < 8 {
            return Vec::new();
        }
        let mut out = Vec::new();
        let mut k = 0u64;
        while k + 2 <= l.stride {
            if !self.slots.contains(&(l.start + (k & !7))) {
                let val = |i: u64| {
                    let o = (l.row_at(i) + k) as usize;
                    u16::from_le_bytes([self.t.data[o], self.t.data[o + 1]]) as i64
                };
                let step = val(1) - val(0);
                if step != 0 && step.abs() <= 2 {
                    let fits = (1..l.count).filter(|&i| val(i) - val(i - 1) == step).count() as u64;
                    if fits * 10 >= (l.count - 1) * 9 {
                        out.push(k);
                    }
                }
            }
            k += 2;
        }
        out
    }

    fn hash_into(&self, at: u64, len: u64, depth: u32, h: &mut DefaultHasher) {
        let mut o = at;
        let end = (at + len).min(self.data_len());
        while o < end {
            if self.slots.contains(&o) && o + 8 <= end {
                let v = self.t.pointer_value(o);
                if let Some(s) = self.string(v) {
                    1u8.hash(h);
                    s.hash(h);
                } else if v < self.data_len() && depth > 0 {
                    2u8.hash(h);
                    let e = self.object_end(v);
                    self.hash_into(v, e - v, depth - 1, h);
                } else {
                    3u8.hash(h);
                }
                o += 8;
            } else {
                self.t.data[o as usize].hash(h);
                o += 1;
            }
        }
    }

    /// A row's display name: the first string it points to.
    pub fn row_name(&self, at: u64, len: u64) -> String {
        for s in self.slots.range(at..at + len) {
            if let Some(st) = self.string(self.t.pointer_value(*s)) {
                if !st.is_empty() {
                    return st.to_string();
                }
            }
        }
        format!("row@0x{at:x}")
    }
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub enum Edit {
    Same(usize, usize),
    /// Only in the second list: its index.
    Insert(usize),
    /// Only in the first list: its index.
    Delete(usize),
}

/// Shortest edit script from `a` to `b` (Myers 1986). Common head and tail are taken off first; each step keeps only its
/// 2d+1 diagonals, so memory is O(D^2) for D edits, not O((N+M) D).
pub fn diff<T: PartialEq>(a: &[T], b: &[T]) -> Vec<Edit> {
    let head = a.iter().zip(b).take_while(|(x, y)| x == y).count();
    let tail = a[head..].iter().rev().zip(b[head..].iter().rev()).take_while(|(x, y)| x == y).count();
    let (ma, mb) = (&a[head..a.len() - tail], &b[head..b.len() - tail]);
    let mut out: Vec<Edit> = (0..head).map(|i| Edit::Same(i, i)).collect();
    for e in myers(ma, mb) {
        out.push(match e {
            Edit::Same(x, y) => Edit::Same(x + head, y + head),
            Edit::Insert(y) => Edit::Insert(y + head),
            Edit::Delete(x) => Edit::Delete(x + head),
        });
    }
    out.extend((0..tail).map(|i| Edit::Same(a.len() - tail + i, b.len() - tail + i)));
    out
}

fn myers<T: PartialEq>(a: &[T], b: &[T]) -> Vec<Edit> {
    let (n, m) = (a.len() as isize, b.len() as isize);
    if n == 0 && m == 0 {
        return Vec::new();
    }
    // trace[d][k + d] = furthest x on diagonal k after d edits
    let mut trace: Vec<Vec<isize>> = Vec::new();
    let get = |t: &Vec<isize>, d: isize, k: isize| -> isize { if k < -d || k > d { -1 } else { t[(k + d) as usize] } };
    let mut done = false;
    let mut d: isize = 0;
    while !done {
        let mut cur = vec![0isize; (2 * d + 1) as usize];
        let mut k = -d;
        while k <= d {
            let mut x = if d == 0 {
                0
            } else {
                let prev = &trace[(d - 1) as usize];
                if k == -d || (k != d && get(prev, d - 1, k - 1) < get(prev, d - 1, k + 1)) { get(prev, d - 1, k + 1) } else { get(prev, d - 1, k - 1) + 1 }
            };
            let mut y = x - k;
            while x < n && y < m && a[x as usize] == b[y as usize] {
                x += 1;
                y += 1;
            }
            cur[(k + d) as usize] = x;
            if x >= n && y >= m {
                done = true;
            }
            k += 2;
        }
        trace.push(cur);
        d += 1;
    }
    let mut edits = Vec::new();
    let (mut x, mut y) = (n, m);
    for d in (0..trace.len() as isize).rev() {
        let k = x - y;
        if d == 0 {
            while x > 0 && y > 0 {
                x -= 1;
                y -= 1;
                edits.push(Edit::Same(x as usize, y as usize));
            }
            break;
        }
        let prev = &trace[(d - 1) as usize];
        let prev_k = if k == -d || (k != d && get(prev, d - 1, k - 1) < get(prev, d - 1, k + 1)) { k + 1 } else { k - 1 };
        let prev_x = get(prev, d - 1, prev_k);
        let prev_y = prev_x - prev_k;
        while x > prev_x && y > prev_y {
            x -= 1;
            y -= 1;
            edits.push(Edit::Same(x as usize, y as usize));
        }
        if x == prev_x {
            y -= 1;
            edits.push(Edit::Insert(y as usize));
        } else {
            x -= 1;
            edits.push(Edit::Delete(x as usize));
        }
    }
    edits.reverse();
    edits
}

/// Pairs the deleted and inserted rows of one diff block as changed rows: first rows with the same name, then, in order, rows
/// with the same pointer layout (rows with no name of their own, such as most AssetTable rows, are told apart this way).
/// -> (pairs (deleted, inserted), deleted rows left, inserted rows left).
pub fn pair_block(va: &View, a: &RowList, vb: &View, b: &RowList, dels: &[usize], ins: &[usize]) -> (Vec<(usize, usize)>, Vec<usize>, Vec<usize>) {
    let name_a = |i: usize| va.row_name(a.row_at(i as u64), a.stride);
    let name_b = |i: usize| vb.row_name(b.row_at(i as u64), b.stride);
    let shape_a = |i: usize| va.slot_pattern(a.row_at(i as u64), a.stride);
    let shape_b = |i: usize| vb.slot_pattern(b.row_at(i as u64), b.stride);
    let mut used = vec![false; ins.len()];
    let mut pairs = Vec::new();
    let mut left = Vec::new();
    for &x in dels {
        let nx = name_a(x);
        let named = !nx.starts_with("row@");
        match (0..ins.len()).find(|&j| !used[j] && named && name_b(ins[j]) == nx) {
            Some(j) => {
                used[j] = true;
                pairs.push((x, ins[j]));
            }
            None => left.push(x),
        }
    }
    let mut still = Vec::new();
    let mut j0 = 0;
    for x in left {
        let sx = shape_a(x);
        match (j0..ins.len()).find(|&j| !used[j] && shape_b(ins[j]) == sx && (name_a(x).starts_with("row@") == name_b(ins[j]).starts_with("row@"))) {
            Some(j) => {
                used[j] = true;
                j0 = j + 1;
                pairs.push((x, ins[j]));
            }
            None => still.push(x),
        }
    }
    let ins_left = ins.iter().enumerate().filter(|(j, _)| !used[*j]).map(|(_, &y)| y).collect();
    pairs.sort();
    (pairs, still, ins_left)
}

/// One row list compared between the dump and a mod.
#[derive(Debug, Default)]
pub struct ListDiff {
    pub rows_base: usize,
    pub rows_mod: usize,
    pub same: usize,
    /// (index in the mod's list, name, name of the base row it follows or None at the start)
    pub inserted: Vec<(usize, String, Option<String>)>,
    pub deleted: Vec<(usize, String)>,
    /// Rows replaced one for one (a delete next to an insert): (base index, mod index, name)
    pub changed: Vec<(usize, usize, String)>,
}

/// Compares two row lists (`a` in the dump's table, `b` in the mod's).
pub fn diff_lists(va: &View, a: &RowList, vb: &View, b: &RowList) -> ListDiff {
    // counters in either copy are left out of both (a mod's tool may count differently)
    let mut skip = va.counter_fields(a);
    for k in vb.counter_fields(b) {
        if !skip.contains(&k) {
            skip.push(k);
        }
    }
    skip.sort();
    let ka: Vec<u64> = (0..a.count).map(|i| va.row_hash(a.row_at(i), a.stride, 2, &skip)).collect();
    let kb: Vec<u64> = (0..b.count).map(|i| vb.row_hash(b.row_at(i), b.stride, 2, &skip)).collect();
    let edits = diff(&ka, &kb);
    let mut d = ListDiff { rows_base: ka.len(), rows_mod: kb.len(), ..Default::default() };
    let name_a = |i: usize| va.row_name(a.row_at(i as u64), a.stride);
    let name_b = |i: usize| vb.row_name(b.row_at(i as u64), b.stride);
    let mut last_base: Option<usize> = None;
    let mut i = 0;
    while i < edits.len() {
        match edits[i] {
            Edit::Same(x, _) => {
                d.same += 1;
                last_base = Some(x);
                i += 1;
            }
            _ => {
                // a block of deletes and inserts: pair them as changed rows (pair_block)
                let mut dels = Vec::new();
                let mut ins = Vec::new();
                while i < edits.len() && !matches!(edits[i], Edit::Same(..)) {
                    match edits[i] {
                        Edit::Delete(x) => dels.push(x),
                        Edit::Insert(y) => ins.push(y),
                        _ => {}
                    }
                    i += 1;
                }
                let (pairs, left_dels, left_ins) = pair_block(va, a, vb, b, &dels, &ins);
                for (x, y) in pairs {
                    d.changed.push((x, y, name_a(x)));
                }
                for y in left_ins {
                    d.inserted.push((y, name_b(y), last_base.map(name_a)));
                }
                for x in left_dels {
                    d.deleted.push((x, name_a(x)));
                }
                if let Some(&x) = dels.iter().max() {
                    last_base = Some(x);
                }
            }
        }
    }
    d
}

#[cfg(test)]
pub(crate) mod tests {
    use super::*;
    use std::collections::HashMap;

    fn apply(a: &[char], b: &[char]) -> Vec<char> {
        let mut out = Vec::new();
        for e in diff(a, b) {
            match e {
                Edit::Same(x, _) => out.push(a[x]),
                Edit::Insert(y) => out.push(b[y]),
                Edit::Delete(_) => {}
            }
        }
        out
    }

    #[test]
    fn myers_gives_back_b() {
        let cases = [("abcabba", "cbabac"), ("", "abc"), ("abc", ""), ("abcdef", "abXcdef"), ("same", "same"), ("xaby", "xbay"), ("", "")];
        for (a, b) in cases {
            let (a, b): (Vec<char>, Vec<char>) = (a.chars().collect(), b.chars().collect());
            assert_eq!(apply(&a, &b), b);
        }
        let a: Vec<char> = "abcdef".chars().collect();
        let b: Vec<char> = "abXcdef".chars().collect();
        assert_eq!(diff(&a, &b).iter().filter(|e| !matches!(e, Edit::Same(..))).count(), 1);
    }

    /// A table whose data is `rows` 32-byte rows (u64 id, ptr name, u64 value, u64 0) pointed to by a root object at the end.
    pub fn row_table(rows: &[(u64, &str, u64)]) -> Table {
        use crate::table::Label;
        let stride = 32u64;
        let data_len = rows.len() as u64 * stride + 16;
        let n_ptr = rows.len() as u64 + 1;
        let labels = vec![Label { at: (data_len - 16) as u32, name: "ROOT".into() }];
        let pool = data_len + n_ptr * 8 + 8;
        let mut names = b"ROOT\0".to_vec();
        let mut data = Vec::new();
        let mut pointers = Vec::new();
        for (id, name, val) in rows {
            data.extend_from_slice(&id.to_le_bytes());
            pointers.push(data.len() as u64);
            data.extend_from_slice(&(pool + names.len() as u64).to_le_bytes());
            names.extend_from_slice(name.as_bytes());
            names.push(0);
            data.extend_from_slice(&val.to_le_bytes());
            data.extend_from_slice(&0u64.to_le_bytes());
        }
        data.extend_from_slice(&(rows.len() as u64).to_le_bytes());
        pointers.push(data.len() as u64);
        data.extend_from_slice(&0u64.to_le_bytes()); // root -> rows at 0
        let mut offs = HashMap::new();
        offs.insert("ROOT", 0u64);
        let t = Table::with_names([0; 16], data, pointers, labels, names, &offs);
        Table::read(&t.write()).unwrap()
    }

    /// The value field of the `row_table` row at `at`.
    pub fn row_value(t: &Table, at: u64) -> u64 {
        u64::from_le_bytes(t.data[at as usize + 16..at as usize + 24].try_into().unwrap())
    }

    #[test]
    fn finds_rows_and_sees_an_insert_as_one_insert() {
        let base = row_table(&[(1, "A", 10), (2, "B", 20), (3, "C", 30), (4, "D", 40), (5, "E", 50)]);
        let modded = row_table(&[(1, "A", 10), (2, "B", 20), (9, "NEW", 99), (3, "C", 30), (4, "D", 41), (5, "E", 50)]);
        // (5 rows: too few for counters, every field compares)
        let (va, vb) = (View::new(&base), View::new(&modded));
        let la = va.row_list_at(0, 3).expect("rows in base");
        assert_eq!((la.stride, la.count), (32, 5));
        let lb = vb.row_list_at(0, 3).expect("rows in mod");
        assert_eq!(lb.count, 6);
        let d = diff_lists(&va, &la, &vb, &lb);
        assert_eq!(d.inserted, vec![(2, "NEW".to_string(), Some("B".to_string()))]);
        assert_eq!(d.changed, vec![(3, 4, "D".to_string())]);
        assert!(d.deleted.is_empty());
        assert_eq!(d.same, 4);
    }

    #[test]
    fn row_numbers_that_shift_after_an_insert_are_not_changes() {
        // the first field numbers the rows; the mod inserts a row after C and numbers every later row again
        let names = ["A", "B", "C", "D", "E", "F", "G", "H", "I", "J"];
        let vals = [7u64, 3, 9, 1, 4, 8, 2, 6, 5, 0];
        let base: Vec<(u64, &str, u64)> = (0..10).map(|i| (100 + i as u64, names[i], vals[i])).collect();
        let mut m: Vec<(u64, &str, u64)> = Vec::new();
        for i in 0..10 {
            if i == 3 {
                m.push((0, "NEW", 42));
            }
            m.push((0, names[i], vals[i]));
        }
        for (k, r) in m.iter_mut().enumerate() {
            r.0 = 100 + k as u64;
        }
        let (tb, tm) = (row_table(&base), row_table(&m));
        let (va, vb) = (View::new(&tb), View::new(&tm));
        let (la, lb) = (va.row_list_at(0, 4).unwrap(), vb.row_list_at(0, 4).unwrap());
        assert_eq!(va.counter_fields(&la), vec![0]); // the low 2 bytes of the row number (the rest stays 0)
        let d = diff_lists(&va, &la, &vb, &lb);
        assert_eq!(d.inserted, vec![(3, "NEW".to_string(), Some("C".to_string()))]);
        assert!(d.changed.is_empty(), "{:?}", d.changed);
        assert_eq!(d.same, 10);
    }
}
