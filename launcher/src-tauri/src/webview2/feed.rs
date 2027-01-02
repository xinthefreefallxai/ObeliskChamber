// SPDX-License-Identifier: GPL-3.0-or-later
//! The same signed release record ships in the exe and on the project branch.
use ring::signature::{UnparsedPublicKey, ECDSA_P256_SHA256_FIXED};
use serde::Deserialize;
use std::path::Path;

#[derive(Deserialize)]
struct Envelope {
    payload: String,
    signature: String,
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
pub(super) struct Release {
    pub version: String,
    pub url: String,
    pub size: u64,
    pub sha256: String,
}

fn decode<const N: usize>(s: &str) -> Option<[u8; N]> {
    if s.len() != N * 2 || !s.is_ascii() {
        return None;
    }
    let mut bytes = [0; N];
    for (i, byte) in bytes.iter_mut().enumerate() {
        *byte = u8::from_str_radix(&s[2 * i..2 * i + 2], 16).ok()?;
    }
    Some(bytes)
}

// Numeric comparison also keeps every version used as a directory name a single component.
pub(super) fn version(s: &str) -> Option<[u32; 4]> {
    let mut parts = s.split('.');
    let mut numbers = [0; 4];
    for n in &mut numbers {
        let part = parts.next()?;
        *n = part.parse().ok()?;
        if part != n.to_string() {
            return None;
        }
    }
    parts.next().is_none().then_some(numbers)
}

fn signed(data: &[u8]) -> Option<Release> {
    let env: Envelope = serde_json::from_slice(data).ok()?;
    let public = decode::<65>(include_str!("../../webview2.pub").trim())?;
    let signature = decode::<64>(&env.signature)?;
    UnparsedPublicKey::new(&ECDSA_P256_SHA256_FIXED, public).verify(env.payload.as_bytes(), &signature).ok()?;
    let release: Release = serde_json::from_str(&env.payload).ok()?;
    version(&release.version)?;
    decode::<32>(&release.sha256)?;
    let path =
        release.url.strip_prefix("https://msedge.sf.dl.delivery.mp.microsoft.com/filestreamingservice/files/")?;
    let (id, file) = path.split_once('/')?;
    if id.len() != 36
        || !id.bytes().all(|b| b.is_ascii_hexdigit() || b == b'-')
        || file != format!("Microsoft.WebView2.FixedVersionRuntime.{}.x64.cab", release.version)
        || !(1..=1024 * 1024 * 1024).contains(&release.size)
    {
        return None;
    }
    Some(release)
}

pub(super) fn bundled() -> Release {
    signed(include_bytes!("../../webview2.json")).expect("invalid embedded WebView2 release")
}

pub(super) fn latest(tools: &Path) -> Result<Release, String> {
    let output = super::helper(tools).arg("--manifest").output().map_err(|e| e.to_string())?;
    if !output.status.success() {
        return Err("WebView2 update feed unavailable".into());
    }
    let remote = signed(&output.stdout).ok_or("Invalid WebView2 update signature or release")?;
    let local = bundled();
    Ok(if version(&remote.version) >= version(&local.version) { remote } else { local })
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn release_is_signed_and_tampering_is_rejected() {
        let text = include_str!("../../webview2.json");
        let r = bundled();
        assert!(signed(text.replace(&r.sha256, &"0".repeat(64)).as_bytes()).is_none());
        let mut env = serde_json::from_str::<serde_json::Value>(text).unwrap();
        env["signature"] = serde_json::Value::String("00".repeat(64));
        assert!(signed(&serde_json::to_vec(&env).unwrap()).is_none());
        assert!(signed(b"{}").is_none());
    }

    #[test]
    fn version_paths_are_numeric() {
        assert!(version("159.0.4402.100") > version("159.0.4402.78"));
        for bad in ["", "..", "1.2.3", "1.2.3.4.5", "1.2.3.4/evil", "1.2.3.+4", "1.2.3.04"] {
            assert_eq!(version(bad), None);
        }
    }
}
