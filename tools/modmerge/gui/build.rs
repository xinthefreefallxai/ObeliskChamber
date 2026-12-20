// The Windows exe's icon and version text (assets/fateloom.rc). Other systems take the window icon from the app itself.
fn main() {
    println!("cargo:rerun-if-changed=assets/fateloom.rc");
    println!("cargo:rerun-if-changed=assets/fateloom.ico");
    if std::env::var("CARGO_CFG_TARGET_OS").as_deref() == Ok("windows") {
        embed_resource::compile("assets/fateloom.rc", embed_resource::NONE).manifest_optional().unwrap();
    }
}
