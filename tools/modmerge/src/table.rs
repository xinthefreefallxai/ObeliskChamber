//! The game's data tables (`romfs/GameData/**/*.bin`), read and written byte for byte.
//!
//! Layout (worked out from the files themselves; little-endian throughout):
//!
//! ```text
//! 0x00  u32 file size
//! 0x04  u32 data size
//! 0x08  u32 pointer count
//! 0x0c  u32 label count
//! 0x10  16 bytes kept as read (0, 1, 0, 0 in every file seen)
//! 0x20  data            data size bytes: the records and the strings they point to
//!       pointers        pointer count x u64: where in the data an 8-byte pointer sits; the pointer holds a data offset, which the
//!                       game turns into an address when it loads the file
//!       labels          label count x (u32 data offset, u32 name offset): named places in the data (a record's id, a table's start)
//!       label names     NUL-terminated UTF-8, the name offsets count from here
//! ```
//!
//! Offsets in pointers and labels count from the start of the data (0x20 in the file).

use std::fmt;

pub const HEADER: usize = 0x20;

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Label {
    /// Data offset the label names.
    pub at: u32,
    pub name: String,
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Table {
    /// Header bytes 0x10..0x20, written back as read.
    pub extra: [u8; 16],
    pub data: Vec<u8>,
    /// Data offsets of the 8-byte pointer slots, in file order.
    pub pointers: Vec<u64>,
    pub labels: Vec<Label>,
    /// The label names as stored, when they are not what `labels` alone gives back (shared or out-of-order names), so an unchanged
    /// table writes the same bytes. None for the plain layout (each label's name follows the previous one).
    names_raw: Option<Vec<u8>>,
    /// Each label's name offset in `names_raw`.
    raw_offsets: Vec<u32>,
}

#[derive(Debug, PartialEq, Eq)]
pub enum Error {
    TooShort,
    Size { header: u32, file: usize },
    Overrun(&'static str),
    PointerOutside { slot: u64 },
    LabelOutside { index: usize },
    BadName { index: usize },
}

impl fmt::Display for Error {
    fn fmt(&self, f: &mut fmt::Formatter) -> fmt::Result {
        match self {
            Error::TooShort => write!(f, "shorter than a table header"),
            Error::Size { header, file } => write!(f, "the header says {header} bytes, the file has {file}"),
            Error::Overrun(what) => write!(f, "the {what} run past the end of the file"),
            Error::PointerOutside { slot } => write!(f, "a pointer slot at data offset 0x{slot:x} is outside the data"),
            Error::LabelOutside { index } => write!(f, "label {index} points outside the data"),
            Error::BadName { index } => write!(f, "label {index}'s name is not a NUL-terminated UTF-8 string inside the name block"),
        }
    }
}

impl std::error::Error for Error {}

fn u32_at(b: &[u8], o: usize) -> u32 {
    u32::from_le_bytes(b[o..o + 4].try_into().unwrap())
}

fn u64_at(b: &[u8], o: usize) -> u64 {
    u64::from_le_bytes(b[o..o + 8].try_into().unwrap())
}

/// The name block `labels` gives in the plain layout: each name once per label, in label order.
fn plain_names(labels: &[Label]) -> Vec<u8> {
    let mut out = Vec::new();
    for l in labels {
        out.extend_from_slice(l.name.as_bytes());
        out.push(0);
    }
    out
}

impl Table {
    pub fn new(extra: [u8; 16], data: Vec<u8>, pointers: Vec<u64>, labels: Vec<Label>) -> Table {
        Table { extra, data, pointers, labels, names_raw: None, raw_offsets: Vec::new() }
    }

    /// Whether this table has the header shape (sizes add up), without reading it all: for telling tables from other `.bin` files.
    pub fn looks_like(b: &[u8]) -> bool {
        if b.len() < HEADER {
            return false;
        }
        let (size, data, ptrs, labels) = (u32_at(b, 0) as usize, u32_at(b, 4) as usize, u32_at(b, 8) as usize, u32_at(b, 12) as usize);
        size == b.len() && HEADER + data + ptrs * 8 + labels * 8 <= size
    }

    pub fn read(b: &[u8]) -> Result<Table, Error> {
        if b.len() < HEADER {
            return Err(Error::TooShort);
        }
        let size = u32_at(b, 0);
        if size as usize != b.len() {
            return Err(Error::Size { header: size, file: b.len() });
        }
        let data_len = u32_at(b, 4) as usize;
        let n_ptr = u32_at(b, 8) as usize;
        let n_lab = u32_at(b, 12) as usize;
        let ptr_at = HEADER.checked_add(data_len).filter(|&e| e <= b.len()).ok_or(Error::Overrun("data"))?;
        let lab_at = n_ptr.checked_mul(8).and_then(|n| ptr_at.checked_add(n)).filter(|&e| e <= b.len()).ok_or(Error::Overrun("pointers"))?;
        let names_at = n_lab.checked_mul(8).and_then(|n| lab_at.checked_add(n)).filter(|&e| e <= b.len()).ok_or(Error::Overrun("labels"))?;
        let data = b[HEADER..ptr_at].to_vec();
        let mut pointers = Vec::with_capacity(n_ptr);
        for i in 0..n_ptr {
            let slot = u64_at(b, ptr_at + 8 * i);
            if slot.checked_add(8).map_or(true, |e| e > data_len as u64) {
                return Err(Error::PointerOutside { slot });
            }
            pointers.push(slot);
        }
        let names = &b[names_at..];
        let mut labels = Vec::with_capacity(n_lab);
        for i in 0..n_lab {
            let at = u32_at(b, lab_at + 8 * i);
            let name_off = u32_at(b, lab_at + 8 * i + 4) as usize;
            if at as usize > data_len {
                return Err(Error::LabelOutside { index: i });
            }
            let rest = names.get(name_off..).ok_or(Error::BadName { index: i })?;
            let end = rest.iter().position(|&c| c == 0).ok_or(Error::BadName { index: i })?;
            let name = std::str::from_utf8(&rest[..end]).map_err(|_| Error::BadName { index: i })?.to_string();
            labels.push(Label { at, name });
        }
        let mut extra = [0u8; 16];
        extra.copy_from_slice(&b[16..32]);
        let mut t = Table { extra, data, pointers, labels, names_raw: None, raw_offsets: Vec::new() };
        // keep the stored name block when the plain layout would not give back the same bytes (and the same name offsets)
        let mut plain_ok = plain_names(&t.labels) == names;
        if plain_ok {
            let mut off = 0usize;
            for i in 0..n_lab {
                if u32_at(b, lab_at + 8 * i + 4) as usize != off {
                    plain_ok = false;
                    break;
                }
                off += t.labels[i].name.len() + 1;
            }
        }
        if !plain_ok {
            t.names_raw = Some(names.to_vec());
            t.raw_offsets = (0..n_lab).map(|i| u32_at(b, lab_at + 8 * i + 4)).collect();
        }
        Ok(t)
    }

    /// The table as a file. A table read and not changed writes the bytes it was read from.
    pub fn write(&self) -> Vec<u8> {
        let (names, offsets): (Vec<u8>, Vec<u32>) = match &self.names_raw {
            Some(raw) if self.raw_offsets.len() == self.labels.len() && self.raw_names_still_match(raw) => (raw.clone(), self.raw_offsets.clone()),
            _ => {
                let mut offs = Vec::with_capacity(self.labels.len());
                let mut off = 0u32;
                for l in &self.labels {
                    offs.push(off);
                    off += l.name.len() as u32 + 1;
                }
                (plain_names(&self.labels), offs)
            }
        };
        let size = HEADER + self.data.len() + self.pointers.len() * 8 + self.labels.len() * 8 + names.len();
        let mut out = Vec::with_capacity(size);
        out.extend_from_slice(&(size as u32).to_le_bytes());
        out.extend_from_slice(&(self.data.len() as u32).to_le_bytes());
        out.extend_from_slice(&(self.pointers.len() as u32).to_le_bytes());
        out.extend_from_slice(&(self.labels.len() as u32).to_le_bytes());
        out.extend_from_slice(&self.extra);
        out.extend_from_slice(&self.data);
        for p in &self.pointers {
            out.extend_from_slice(&p.to_le_bytes());
        }
        for (l, o) in self.labels.iter().zip(&offsets) {
            out.extend_from_slice(&l.at.to_le_bytes());
            out.extend_from_slice(&o.to_le_bytes());
        }
        out.extend_from_slice(&names);
        out
    }

    /// Whether the stored name block still names every label as `labels` does (the labels were not renamed since reading).
    fn raw_names_still_match(&self, raw: &[u8]) -> bool {
        self.labels.iter().zip(&self.raw_offsets).all(|(l, &o)| {
            let s = &raw[o as usize..];
            s.len() > l.name.len() && &s[..l.name.len()] == l.name.as_bytes() && s[l.name.len()] == 0
        })
    }

    /// The name block as the file holds it (label names, and in the game's files the strings pointers point to as well).
    pub fn names_block(&self) -> std::borrow::Cow<'_, [u8]> {
        match &self.names_raw {
            Some(raw) => std::borrow::Cow::Borrowed(raw.as_slice()),
            None => std::borrow::Cow::Owned(plain_names(&self.labels)),
        }
    }

    /// A table with a given name block: each label's name is at `offsets[name]` in it (model.rs builds both).
    pub fn with_names(extra: [u8; 16], data: Vec<u8>, pointers: Vec<u64>, labels: Vec<Label>, block: Vec<u8>, offsets: &std::collections::HashMap<&str, u64>) -> Table {
        let raw_offsets = labels.iter().map(|l| offsets[l.name.as_str()] as u32).collect();
        Table { extra, data, pointers, labels, names_raw: Some(block), raw_offsets }
    }

    /// The value of the pointer at data offset `slot` (a data offset itself).
    pub fn pointer_value(&self, slot: u64) -> u64 {
        u64_at(&self.data, slot as usize)
    }

    /// Arrays the data describes: data offset of the first element -> length in bytes.
    ///
    /// The game's tables store a list as a 16-byte header: u16 element count, u16 element size, u32 zero, then the pointer to
    /// the elements (AssetTable rows: +0x20 count, +0x28 condition list). Across the 305 dump tables 71,496 such headers end
    /// exactly where the next object starts, 1,738 end before it (padding) and 15 run past a pointer into their middle (a
    /// shared tail). Knowing the real length matters when a mod packs lists back to back or leaves old entries behind: object
    /// boundaries alone would put them in the wrong list. When two headers point at one place the longer length is kept.
    pub fn arrays(&self) -> std::collections::BTreeMap<u64, u64> {
        let mut out = std::collections::BTreeMap::new();
        let data_len = self.data.len() as u64;
        let slots: std::collections::HashSet<u64> = self.pointers.iter().copied().collect();
        for &s in &self.pointers {
            // the header word must not be another pointer (a low pointer value can look like a count and size)
            if s < 8 || s + 8 > data_len || slots.contains(&(s - 8)) {
                continue;
            }
            let v = self.pointer_value(s);
            if v == 0 || v >= data_len {
                continue;
            }
            let w = u32_at(&self.data, (s - 8) as usize);
            let hi = u32_at(&self.data, (s - 4) as usize);
            let (n, size) = ((w & 0xffff) as u64, (w >> 16) as u64);
            if hi != 0 || n == 0 || size == 0 || size % 4 != 0 || size > 0x1000 || v + n * size > data_len {
                continue;
            }
            let e = out.entry(v).or_insert(0);
            *e = (*e).max(n * size);
        }
        out
    }
}

#[cfg(test)]
pub(crate) mod tests {
    use super::*;

    /// A small table: two 16-byte records, each with a u32 field and a pointer to its name string, then the strings.
    pub fn sample() -> Table {
        let mut data = Vec::new();
        // record 0 at 0x00: field 7, pointer to "ALPHA" at 0x20; record 1 at 0x10: field 9, pointer to "BETA" at 0x26
        for (field, s) in [(7u32, 0x20u64), (9, 0x26)] {
            data.extend_from_slice(&field.to_le_bytes());
            data.extend_from_slice(&[0; 4]);
            data.extend_from_slice(&s.to_le_bytes());
        }
        data.extend_from_slice(b"ALPHA\0BETA\0\0");
        let labels = vec![Label { at: 0, name: "ID_A".into() }, Label { at: 0x10, name: "ID_B".into() }];
        let mut extra = [0u8; 16];
        extra[4] = 1;
        Table::new(extra, data, vec![8, 0x18], labels)
    }

    /// As the game's files: two labelled records whose pointers point into the name block (strings) and one to an array.
    ///   ID_A @0x00: u64 1, ptr "alpha"      ID_B @0x10: u64 2, ptr "beta", ptr -> @0x28      @0x28: u64 3
    pub fn sample_with_pool() -> Table {
        let names = b"ID_A\0ID_B\0alpha\0beta\0".to_vec();
        let data_len = 0x30u64;
        let pointers = vec![8u64, 0x18, 0x20];
        let pool = data_len + pointers.len() as u64 * 8 + 2 * 8;
        let mut data = Vec::new();
        data.extend_from_slice(&1u64.to_le_bytes());
        data.extend_from_slice(&(pool + 10).to_le_bytes());
        data.extend_from_slice(&2u64.to_le_bytes());
        data.extend_from_slice(&(pool + 16).to_le_bytes());
        data.extend_from_slice(&0x28u64.to_le_bytes());
        data.extend_from_slice(&3u64.to_le_bytes());
        let labels = vec![Label { at: 0, name: "ID_A".into() }, Label { at: 0x10, name: "ID_B".into() }];
        let mut offs = std::collections::HashMap::new();
        offs.insert("ID_A", 0u64);
        offs.insert("ID_B", 5u64);
        let t = Table::with_names([0; 16], data, pointers, labels, names, &offs);
        Table::read(&t.write()).unwrap()
    }

    #[test]
    fn round_trip_plain() {
        let t = sample();
        let b = t.write();
        assert_eq!(u32_at(&b, 0) as usize, b.len());
        let back = Table::read(&b).unwrap();
        assert_eq!(back, t);
        assert_eq!(back.write(), b);
        assert!(Table::looks_like(&b));
        assert_eq!(back.pointer_value(0x18), 0x26);
    }

    #[test]
    fn round_trip_shared_names_keeps_bytes() {
        // two labels sharing one stored name, then a name block the plain layout would not give back
        let t = sample();
        let mut b = t.write();
        let lab_at = HEADER + t.data.len() + 16;
        b[lab_at + 12..lab_at + 16].copy_from_slice(&0u32.to_le_bytes()); // label 1 now names "ID_A" too
        let back = Table::read(&b).unwrap();
        assert_eq!(back.labels[1].name, "ID_A");
        assert_eq!(back.write(), b);
    }

    #[test]
    fn renamed_label_falls_back_to_plain_names() {
        let t = sample();
        let mut b = t.write();
        let lab_at = HEADER + t.data.len() + 16;
        b[lab_at + 12..lab_at + 16].copy_from_slice(&0u32.to_le_bytes());
        let mut back = Table::read(&b).unwrap();
        back.labels[1].name = "ID_C".into();
        let again = Table::read(&back.write()).unwrap();
        assert_eq!(again.labels[1].name, "ID_C");
        assert_eq!(again.labels[0].name, "ID_A");
    }

    #[test]
    fn bad_files_are_refused() {
        let b = sample().write();
        assert_eq!(Table::read(&b[..10]), Err(Error::TooShort));
        let mut short = b.clone();
        short.pop();
        assert!(matches!(Table::read(&short), Err(Error::Size { .. })));
        let mut wild = b.clone();
        let ptr_at = HEADER + sample().data.len();
        wild[ptr_at..ptr_at + 8].copy_from_slice(&0x1000u64.to_le_bytes());
        assert!(matches!(Table::read(&wild), Err(Error::PointerOutside { .. })));
    }
}
