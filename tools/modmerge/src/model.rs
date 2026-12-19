//! A table as a graph of objects, for comparing and merging without knowing each table's record layout.
//!
//! The data splits at every label and at every place a pointer points to: each piece is one object (a record, an array, a list
//! of pointers). A pointer that points into the name block at the end of the file is a string. Inside an object, every 8-byte
//! pointer slot becomes a reference (to a string or to another object) and the rest stays bytes, so two copies of a table compare
//! equal when they hold the same records and strings, wherever each one put them.
//!
//! Objects are named so that the same object has the same name in the dump's copy and in a mod's copy:
//! - a labelled object by its label (the game's own record id, such as `PID_…`);
//! - an object only pointers reach, by the first object that points to it and the field: `Person:PID_A+0x58`;
//! - anything else (padding, a block nothing points to) by the last named object before it: `PID_A>1`.

use std::collections::{BTreeMap, BTreeSet, HashMap};

use crate::table::Table;

#[derive(Clone, Debug, PartialEq, Eq, Hash, PartialOrd, Ord)]
pub enum Ref {
    Str(String),
    Obj(String),
    /// A pointer whose target is neither a string nor an object start (the middle of an object): object name and offset in it.
    Inside(String, u64),
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub enum Field {
    /// Plain bytes (any length; a run between pointer slots).
    Bytes(Vec<u8>),
    Ptr(Ref),
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Object {
    pub name: String,
    /// Whether the name is a label of the table (written back as a label).
    pub labelled: bool,
    /// Data offset in the file it was read from (for messages only).
    pub at: u64,
    pub fields: Vec<Field>,
}

impl Object {
    pub fn len(&self) -> usize {
        self.fields.iter().map(|f| match f { Field::Bytes(b) => b.len(), Field::Ptr(_) => 8 }).sum()
    }
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Model {
    pub extra: [u8; 16],
    /// In file order.
    pub objects: Vec<Object>,
    /// Labels that name the same offset as an earlier label: (label, the object it names). Kept so a rebuilt table has them all.
    pub alias_labels: Vec<(String, String)>,
}

/// Where the name block starts, as a data offset (pointers into it are strings).
fn pool_start(t: &Table) -> u64 {
    (t.data.len() + t.pointers.len() * 8 + t.labels.len() * 8) as u64
}

impl Model {
    pub fn from_table(t: &Table) -> Model {
        Model::from_table_split(t, &BTreeSet::new())
    }

    /// As from_table, with objects also starting at `extra` data offsets (each row of a row list, so rows can be moved and
    /// copied one by one).
    pub fn from_table_split(t: &Table, extra: &BTreeSet<u64>) -> Model {
        let pool = pool_start(t);
        let names = t.names_block();
        let string_at = |v: u64| -> Option<String> {
            let o = v.checked_sub(pool)? as usize;
            let rest = names.get(o..)?;
            let end = rest.iter().position(|&c| c == 0)?;
            Some(String::from_utf8_lossy(&rest[..end]).into_owned())
        };
        let data_len = t.data.len() as u64;
        let slots: BTreeSet<u64> = t.pointers.iter().copied().collect();
        // object starts: 0, labels, pointer targets inside the data
        let mut starts: BTreeSet<u64> = BTreeSet::new();
        starts.insert(0);
        starts.extend(extra.iter().copied().filter(|&o| o < t.data.len() as u64));
        for l in &t.labels {
            if (l.at as u64) < data_len {
                starts.insert(l.at as u64);
            }
        }
        // a pointer into the middle of a counted array (a shared tail) refers inside it rather than cutting it in two, so the
        // array moves and copies whole
        let arrays = t.arrays();
        let inside_array = |v: u64| arrays.range(..v).next_back().is_some_and(|(&a, &len)| v < a + len);
        for &s in &slots {
            let v = t.pointer_value(s);
            if v < data_len && !(inside_array(v) && !starts.contains(&v)) {
                starts.insert(v);
            }
        }
        // a pointer slot never straddles an object start (an object starting inside a slot would be odd); keep slots whole
        let starts: Vec<u64> = starts.into_iter().filter(|&s| !slots.range(s.saturating_sub(7)..s).any(|_| true) || slots.contains(&s)).collect();
        let index_of = |off: u64| -> usize { starts.partition_point(|&s| s <= off) - 1 };
        // names: labels first
        let mut name: Vec<Option<(String, bool)>> = vec![None; starts.len()];
        let mut alias_labels = Vec::new();
        for l in &t.labels {
            let o = l.at as u64;
            if o >= data_len {
                continue;
            }
            let i = index_of(o);
            if starts[i] != o {
                continue;
            }
            match &name[i] {
                None => name[i] = Some((l.name.clone(), true)),
                Some((first, _)) => alias_labels.push((l.name.clone(), first.clone())),
            }
        }
        // then pointer paths, in file order of the pointing slot, repeated until nothing new is named (a chain of unnamed objects)
        loop {
            let mut changed = false;
            for &s in &slots {
                let v = t.pointer_value(s);
                if v >= data_len {
                    continue;
                }
                let ti = index_of(v);
                if starts[ti] != v || name[ti].is_some() {
                    continue;
                }
                let si = index_of(s);
                if let Some((parent, _)) = &name[si] {
                    name[ti] = Some((format!("{parent}+0x{:x}", s - starts[si]), false));
                    changed = true;
                }
            }
            if !changed {
                break;
            }
        }
        // the rest: after the last named object
        let mut last = String::from("<start>");
        let mut k = 0;
        for n in name.iter_mut() {
            match n {
                Some((s, _)) => {
                    last = s.clone();
                    k = 0;
                }
                None => {
                    k += 1;
                    *n = Some((format!("{last}>{k}"), false));
                }
            }
        }
        let names_of: Vec<(String, bool)> = name.into_iter().map(Option::unwrap).collect();
        // two objects can still get the same path name (a cycle of unnamed objects): make names unique by order
        let mut seen: HashMap<String, u32> = HashMap::new();
        let names_of: Vec<(String, bool)> = names_of
            .into_iter()
            .map(|(n, l)| {
                let c = seen.entry(n.clone()).or_insert(0);
                *c += 1;
                if *c == 1 { (n, l) } else { (format!("{n}#{c}"), l) }
            })
            .collect();
        let mut objects = Vec::with_capacity(starts.len());
        for (i, &s) in starts.iter().enumerate() {
            let e = starts.get(i + 1).copied().unwrap_or(data_len);
            let mut fields = Vec::new();
            let mut run = Vec::new();
            let mut o = s;
            while o < e {
                if slots.contains(&o) && o + 8 <= e {
                    if !run.is_empty() {
                        fields.push(Field::Bytes(std::mem::take(&mut run)));
                    }
                    let v = t.pointer_value(o);
                    let r = if let Some(st) = string_at(v) {
                        Ref::Str(st)
                    } else if v < data_len {
                        let ti = index_of(v);
                        if starts[ti] == v { Ref::Obj(names_of[ti].0.clone()) } else { Ref::Inside(names_of[ti].0.clone(), v - starts[ti]) }
                    } else {
                        Ref::Inside("<outside>".into(), v)
                    };
                    fields.push(Field::Ptr(r));
                    o += 8;
                } else {
                    run.push(t.data[o as usize]);
                    o += 1;
                }
            }
            if !run.is_empty() {
                fields.push(Field::Bytes(run));
            }
            let (n, labelled) = names_of[i].clone();
            objects.push(Object { name: n, labelled, at: s, fields });
        }
        Model { extra: t.extra, objects, alias_labels }
    }

    pub fn by_name(&self) -> HashMap<&str, &Object> {
        self.objects.iter().map(|o| (o.name.as_str(), o)).collect()
    }

    /// Lays the objects out again (in order, 8-aligned where they were) with a fresh name block: strings once each, labels first.
    pub fn to_table(&self) -> Table {
        // offsets
        let mut at: HashMap<&str, u64> = HashMap::new();
        let mut off = 0u64;
        for o in &self.objects {
            at.insert(o.name.as_str(), off);
            off += o.len() as u64;
        }
        let data_len = off;
        // name block: labels in object order, then aliases, then every string a pointer uses, each once
        let mut labels: Vec<(String, u64)> = self.objects.iter().filter(|o| o.labelled).map(|o| (o.name.clone(), at[o.name.as_str()])).collect();
        for (alias, of) in &self.alias_labels {
            if let Some(&a) = at.get(of.as_str()) {
                labels.push((alias.clone(), a));
            }
        }
        let mut strings: Vec<String> = labels.iter().map(|(n, _)| n.clone()).collect();
        let mut str_index: HashMap<String, usize> = HashMap::new();
        for (i, s) in strings.iter().enumerate() {
            str_index.entry(s.clone()).or_insert(i);
        }
        for o in &self.objects {
            for f in &o.fields {
                if let Field::Ptr(Ref::Str(s)) = f {
                    if !str_index.contains_key(s) {
                        str_index.insert(s.clone(), strings.len());
                        strings.push(s.clone());
                    }
                }
            }
        }
        let mut block = Vec::new();
        let mut str_off: HashMap<&str, u64> = HashMap::new();
        for s in &strings {
            if !str_off.contains_key(s.as_str()) {
                str_off.insert(s.as_str(), block.len() as u64);
                block.extend_from_slice(s.as_bytes());
                block.push(0);
            }
        }
        let n_ptr = self.objects.iter().flat_map(|o| &o.fields).filter(|f| matches!(f, Field::Ptr(_))).count() as u64;
        let pool = data_len + n_ptr * 8 + labels.len() as u64 * 8;
        let mut data = Vec::with_capacity(data_len as usize);
        let mut pointers = Vec::with_capacity(n_ptr as usize);
        for o in &self.objects {
            for f in &o.fields {
                match f {
                    Field::Bytes(b) => data.extend_from_slice(b),
                    Field::Ptr(r) => {
                        pointers.push(data.len() as u64);
                        let v = match r {
                            Ref::Str(s) => pool + str_off[s.as_str()],
                            Ref::Obj(n) => at.get(n.as_str()).copied().unwrap_or(0),
                            Ref::Inside(n, k) => at.get(n.as_str()).map_or(*k, |a| a + k),
                        };
                        data.extend_from_slice(&v.to_le_bytes());
                    }
                }
            }
        }
        let labels = labels
            .into_iter()
            .map(|(name, a)| crate::table::Label { at: a as u32, name })
            .collect();
        Table::with_names(self.extra, data, pointers, labels, block, &str_off)
    }
}

/// What a mod changed in one table, against the dump's copy.
#[derive(Debug, Default, PartialEq, Eq)]
pub struct Changes {
    pub added: Vec<String>,
    pub removed: Vec<String>,
    /// Object name -> field indexes that differ (or None when the object's shape changed: other fields or length).
    pub changed: BTreeMap<String, Option<Vec<usize>>>,
}

pub fn compare(base: &Model, other: &Model) -> Changes {
    let b = base.by_name();
    let o = other.by_name();
    let mut c = Changes::default();
    for ob in &other.objects {
        match b.get(ob.name.as_str()) {
            None => c.added.push(ob.name.clone()),
            Some(bb) if bb.fields == ob.fields => {}
            Some(bb) => {
                let same_shape = bb.fields.len() == ob.fields.len()
                    && bb.fields.iter().zip(&ob.fields).all(|(x, y)| match (x, y) {
                        (Field::Bytes(p), Field::Bytes(q)) => p.len() == q.len(),
                        (Field::Ptr(_), Field::Ptr(_)) => true,
                        _ => false,
                    });
                let diff = same_shape.then(|| (0..bb.fields.len()).filter(|&i| bb.fields[i] != ob.fields[i]).collect());
                c.changed.insert(ob.name.clone(), diff);
            }
        }
    }
    for bb in &base.objects {
        if !o.contains_key(bb.name.as_str()) {
            c.removed.push(bb.name.clone());
        }
    }
    c
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::table::tests::sample_with_pool;

    #[test]
    fn objects_and_strings() {
        let t = sample_with_pool();
        let m = Model::from_table(&t);
        let names: Vec<&str> = m.objects.iter().map(|o| o.name.as_str()).collect();
        assert_eq!(names, ["ID_A", "ID_B", "ID_B+0x10"]);
        assert_eq!(m.objects[0].fields[1], Field::Ptr(Ref::Str("alpha".into())));
        assert_eq!(m.objects[1].fields[2], Field::Ptr(Ref::Obj("ID_B+0x10".into())));
    }

    #[test]
    fn rebuilt_table_reads_back_to_the_same_model() {
        let t = sample_with_pool();
        let m = Model::from_table(&t);
        let back = Model::from_table(&Table::read(&m.to_table().write()).unwrap());
        assert_eq!(back.objects.iter().map(|o| (&o.name, &o.fields)).collect::<Vec<_>>(), m.objects.iter().map(|o| (&o.name, &o.fields)).collect::<Vec<_>>());
    }

    #[test]
    fn compare_sees_a_moved_string_as_no_change_and_a_field_edit_as_one() {
        let t = sample_with_pool();
        let base = Model::from_table(&t);
        let mut m = base.clone();
        // the same content laid out again (strings move): no change
        let relaid = Model::from_table(&Table::read(&m.to_table().write()).unwrap());
        assert_eq!(compare(&base, &relaid), Changes::default());
        // one byte of ID_B's first field
        if let Field::Bytes(b) = &mut m.objects[1].fields[0] {
            b[0] = 42;
        }
        let c = compare(&base, &m);
        assert_eq!(c.changed.get("ID_B"), Some(&Some(vec![0])));
        assert!(c.added.is_empty() && c.removed.is_empty());
    }
    #[test]
    fn a_counted_array_stays_whole_when_something_points_into_it() {
        use crate::table::Table;
        // 0x00: header (count 2, size 0x10) + pointer to 0x20; 0x10: plain pointer to 0x30 (the array's second element)
        let mut data = Vec::new();
        data.extend_from_slice(&(2u32 | 0x10 << 16).to_le_bytes());
        data.extend_from_slice(&0u32.to_le_bytes());
        data.extend_from_slice(&0x20u64.to_le_bytes());
        data.extend_from_slice(&7u64.to_le_bytes());
        data.extend_from_slice(&0x30u64.to_le_bytes());
        data.extend_from_slice(&[0xaa; 0x20]);
        let t = Table::with_names([0; 16], data, vec![8, 0x18], vec![], vec![], &Default::default());
        let t = Table::read(&t.write()).unwrap();
        assert_eq!(t.arrays().get(&0x20), Some(&0x20));
        let m = Model::from_table(&t);
        let arr = m.objects.iter().find(|o| o.at == 0x20).unwrap();
        assert_eq!(arr.len(), 0x20);
        assert!(m.objects.iter().all(|o| o.at != 0x30));
        assert_eq!(Model::from_table(&Table::read(&m.to_table().write()).unwrap()), m);
    }

}
