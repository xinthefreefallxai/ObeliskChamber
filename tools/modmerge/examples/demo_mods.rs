// Writes a small made-up game RomFS and mods folder for trying Fateloom (screenshots, by-hand checks): no game data.
// cargo run --example demo_mods -- <folder>  ->  <folder>/romfs, <folder>/mods
use obelisk_modmerge::table::{Label, Table};
use std::collections::HashMap;
use std::fs;
use std::path::Path;

fn row_table(rows: &[(u64, &str, u64)]) -> Table {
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
    data.extend_from_slice(&0u64.to_le_bytes());
    let mut offs = HashMap::new();
    offs.insert("ROOT", 0u64);
    let t = Table::with_names([0; 16], data, pointers, labels, names, &offs);
    Table::read(&t.write()).unwrap()
}

fn put(p: &Path, b: &[u8]) {
    fs::create_dir_all(p.parent().unwrap()).unwrap();
    fs::write(p, b).unwrap();
}

fn main() {
    let root = std::env::args().nth(1).expect("folder");
    let root = Path::new(&root);
    // only a folder this example made is replaced
    if root.exists() {
        if !root.join("fateloom_demo.txt").is_file() {
            eprintln!("{} exists and is not a demo folder; give a new folder", root.display());
            std::process::exit(2);
        }
        fs::remove_dir_all(root).expect("remove the old demo");
    }
    fs::create_dir_all(root).expect("create");
    fs::write(root.join("fateloom_demo.txt"), "made by cargo run --example demo_mods\n").expect("marker");
    let v = [(1, "IID_IronSword", 5), (2, "IID_SteelSword", 8), (3, "IID_Vulnerary", 1), (4, "IID_SilverLance", 12), (5, "IID_Elixir", 3), (6, "IID_KillerBow", 9)];
    put(&root.join("romfs/GameData/Item.bin"), &row_table(&v).write());
    put(&root.join("romfs/GameData/Shop.bin"), &row_table(&v).write());
    put(&root.join("romfs/UI/Title.png"), b"title");
    let m = root.join("mods");
    put(&m.join("Bigger Shops/romfs/GameData/Shop.bin"), &row_table(&[v[0], (7, "IID_HeroSword", 20), v[1], v[2], v[3], v[4], v[5]]).write());
    put(&m.join("Rebalanced Weapons/romfs/GameData/Item.bin"), &row_table(&[v[0], (2, "IID_SteelSword", 10), v[2], v[3], v[4], v[5]]).write());
    put(&m.join("Rebalanced Weapons/romfs/GameData/Shop.bin"), &row_table(&[v[0], v[1], v[2], (4, "IID_SilverLance", 14), v[4], v[5]]).write());
    put(&m.join("Hard Mode/romfs/GameData/Item.bin"), &row_table(&[v[0], (2, "IID_SteelSword", 6), v[2], v[3], v[4], (6, "IID_KillerBow", 11)]).write());
    put(&m.join("Hard Mode/romfs/UI/Title.png"), b"hard");
    put(&m.join("New Title Screen/romfs/UI/Title.png"), b"new");
    let bid = "DB93B0125F4850601D61C3EDDE012F8EB2ECFE77";
    put(&m.join("Smarter Foes/exefs/SmarterFoes.dll"), b"MZ");
    put(&m.join("Smarter Foes/exefs/SmarterFoes.sites"), format!("@nsobid {bid}\n# enemy target choice\nmidhook 0x7101220828\n").as_bytes());
    put(&m.join("Smarter Foes/hooks.txt"), b"about = Enemies pick weaker targets and retreat when hurt\n0x7101220828 = Scores each target by how easily it can be beaten\n0x710005d170 = Checks every frame whether a hurt enemy should retreat\n");
    put(&m.join("Frame Counter/exefs/FrameCounter.dll"), b"MZ");
    put(&m.join("Frame Counter/hooks.txt"), format!("about = Shows a frame time graph\n@nsobid {bid}\n0x710005d170 = Records how long each frame took\n").as_bytes());
    println!("{}", root.display());
}
