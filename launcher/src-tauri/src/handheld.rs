// SPDX-License-Identifier: GPL-3.0-or-later
//! Whether this PC is a gaming handheld, so a first Set up can pick the Handheld graphics preset (settings.rs). The same boards as the
//! runtime's host_board_is_handheld (runtime/src/host_device.cpp, where each name's source is given): keep the two in step.

/// SMBIOS product name, family and version, any case.
fn board_is_handheld(product: &str, family: &str, version: &str) -> bool {
    let [product, family, version] = [product, family, version].map(|s| s.trim().to_ascii_lowercase());
    product == "jupiter"
        || product == "galileo"
        || family.starts_with("legion go")
        || version.starts_with("legion go")
        || [&product, &family].iter().any(|s| s.starts_with("rog ally") || s.starts_with("rog xbox ally"))
        || product.starts_with("claw ")
}

#[cfg(windows)]
fn smbios(value: &str, _dmi_file: &str) -> String {
    use windows_sys::Win32::System::Registry::{RegGetValueW, HKEY_LOCAL_MACHINE, RRF_RT_REG_SZ};
    let wide = |s: &str| s.encode_utf16().chain(Some(0)).collect::<Vec<u16>>();
    let (key, value) = (wide("HARDWARE\\DESCRIPTION\\System\\BIOS"), wide(value));
    let mut buf = [0u16; 256];
    let mut bytes = std::mem::size_of_val(&buf) as u32;
    // SAFETY: the strings are NUL-terminated, `bytes` is the buffer's size in bytes, and both outlive the call
    let r = unsafe {
        RegGetValueW(HKEY_LOCAL_MACHINE, key.as_ptr(), value.as_ptr(), RRF_RT_REG_SZ, std::ptr::null_mut(), buf.as_mut_ptr().cast(), &mut bytes)
    };
    if r != 0 {
        return String::new();
    }
    String::from_utf16_lossy(&buf[..buf.iter().position(|&c| c == 0).unwrap_or(buf.len())])
}

#[cfg(not(windows))]
fn smbios(_value: &str, dmi_file: &str) -> String {
    std::fs::read_to_string(format!("/sys/class/dmi/id/{dmi_file}")).unwrap_or_default()
}

pub fn is_handheld() -> bool {
    std::env::var("SteamDeck").is_ok_and(|v| v.trim() == "1")
        || board_is_handheld(
            &smbios("SystemProductName", "product_name"),
            &smbios("SystemFamily", "product_family"),
            &smbios("SystemVersion", "product_version"),
        )
}

#[cfg(test)]
mod tests {
    use super::board_is_handheld;

    #[test]
    fn known_handhelds_match_and_other_pcs_do_not() {
        for (product, family, version) in [
            ("Jupiter\n", "Aerith", "1"),
            ("Galileo", "Sephiroth", ""),
            ("83N6", "Legion Go S 8APU1", ""),
            ("83E1", "", "Legion Go 8APU1"),
            ("ROG Ally X RC72LA_RC72LA", "ROG Ally", "1.0"),
            ("ROG Xbox Ally X RC73XA_RC73XA", "", ""),
            ("Claw 8 AI+ A2VM", "", ""),
        ] {
            assert!(board_is_handheld(product, family, version), "{product}");
        }
        for (product, family, version) in [
            ("", "", ""),
            ("System Product Name", "ASUS ROG STRIX", "System Version"),
            ("ROG Zephyrus G14", "ROG Zephyrus", "1.0"),
            ("82WQ", "Legion Pro 7 16IRX8H", "Legion Pro 7 16IRX8H"),
        ] {
            assert!(!board_is_handheld(product, family, version), "{product}");
        }
    }
}
