// Times row-list finding on a synthetic table shaped like the big game tables (6000 rows of 0x180, 20 pointers each, every
// row labelled, each row pointing to its own 3-entry sub-list of 16-byte entries).
use obelisk_modmerge::rows::View;
use obelisk_modmerge::table::{Label, Table};
use std::collections::HashMap;
fn main() {
    let rows = 6000u64;
    let stride = 0x180u64;
    let sub = 48u64;
    let data_len = rows * stride + rows * sub;
    let mut data = vec![0u8; data_len as usize];
    let mut pointers = Vec::new();
    let mut labels = Vec::new();
    let mut names = Vec::new();
    for r in 0..rows {
        let at = r * stride;
        labels.push(Label { at: at as u32, name: format!("R{r}") });
        names.extend_from_slice(format!("R{r}\0").as_bytes());
        for k in [8u64, 0x30, 0x40, 0x48, 0x50, 0x68, 0x78, 0x88, 0x90, 0xa0, 0xb0, 0xd8, 0xe8, 0x110, 0x128, 0x158] {
            if k == 0x50 && r % 7 != 0 {
                continue; // an optional pointer most rows leave empty
            }
            pointers.push(at + k);
        }
        let s = rows * stride + r * sub;
        pointers.push(at + 0x170);
        data[(at + 0x170) as usize..(at + 0x178) as usize].copy_from_slice(&s.to_le_bytes());
        for e in 0..3 {
            pointers.push(s + e * 16);
        }
    }
    let n_lab = labels.len() as u64;
    let pool = data_len + pointers.len() as u64 * 8 + n_lab * 8;
    for &p in &pointers {
        let cur = u64::from_le_bytes(data[p as usize..p as usize + 8].try_into().unwrap());
        if cur == 0 {
            data[p as usize..p as usize + 8].copy_from_slice(&pool.to_le_bytes());
        }
    }
    let mut offs = HashMap::new();
    let mut o = 0u64;
    let lab_names: Vec<String> = labels.iter().map(|l| l.name.clone()).collect();
    for n in &lab_names {
        offs.insert(n.as_str(), o);
        o += n.len() as u64 + 1;
    }
    let t = Table::with_names([0; 16], data, pointers, labels, names, &offs);
    let t0 = std::time::Instant::now();
    let v = View::new(&t);
    let l = v.row_lists(4);
    println!("{} lists in {:?}; first {:?}", l.len(), t0.elapsed(), l.first());
}
