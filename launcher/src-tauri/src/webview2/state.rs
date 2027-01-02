// SPDX-License-Identifier: GPL-3.0-or-later
use super::{complete, feed::version};
use serde::{Deserialize, Serialize};
use std::{fs, path::Path};

const WEEK: u64 = 7 * 24 * 60 * 60;

#[derive(Default, Deserialize, Serialize, Debug)]
#[serde(default)]
pub(super) struct State {
    pub active: String,
    pub previous: String,
    pub pending: String,
    pub failed: String,
    pub checked: u64,
}

impl State {
    pub fn load(root: &Path) -> Self {
        let mut state: Self = fs::read(root.join("state.json"))
            .ok()
            .and_then(|data| serde_json::from_slice(&data).ok())
            .unwrap_or_default();
        for v in [&mut state.active, &mut state.previous, &mut state.pending, &mut state.failed] {
            if version(v).is_none() {
                v.clear();
            }
        }
        // Migrate the original single-version cache without another download.
        if state.active.is_empty() && complete(&root.join("159.0.4402.78")) {
            state.active = "159.0.4402.78".into();
        }
        state
    }

    pub fn save(&self, root: &Path) -> Result<(), String> {
        crate::settings::write_atomic(&root.join("state.json"), &serde_json::to_string(self).unwrap())
    }

    pub fn due(&self, now: u64) -> bool {
        self.checked == 0 || now < self.checked || now - self.checked >= WEEK
    }

    pub fn accepts(&self, candidate: &str) -> bool {
        version(candidate) > version(&self.active) && candidate != self.failed
    }

    // Save the fallback *before* trying a new browser. A crash, blank page or
    // closed window before the frontend confirms leaves the old version active.
    pub fn select(&mut self, root: &Path) -> Result<Option<String>, String> {
        let valid = |v: &str| !v.is_empty() && complete(&root.join(v));
        if !valid(&self.active) && valid(&self.previous) {
            self.failed = std::mem::replace(&mut self.active, std::mem::take(&mut self.previous));
            self.save(root)?;
        }
        if !self.pending.is_empty() {
            let next = std::mem::take(&mut self.pending);
            if self.accepts(&next) && valid(&next) {
                self.failed = next.clone();
                self.save(root)?;
                return Ok(Some(next));
            }
            self.save(root)?;
        }
        Ok(valid(&self.active).then(|| self.active.clone()))
    }

    pub fn confirm(&mut self, root: &Path, running: &str) -> Result<(), String> {
        if self.active != running {
            self.previous = std::mem::replace(&mut self.active, running.into());
            self.failed.clear();
            self.save(root)?;
        }
        // A trial that never reached ready() may have left a full runtime behind.
        // After a successful boot keep the failure record, but reclaim its files.
        // Retry locked directories on later starts, under the prefix lease.
        let Ok(entries) = fs::read_dir(root) else { return Ok(()) };
        for entry in entries.flatten() {
            let Ok(name) = entry.file_name().into_string() else { continue };
            if version(&name).is_none() || name == self.active || name == self.previous || name == self.pending {
                continue;
            }
            if entry.file_type().is_ok_and(|t| t.is_dir()) && complete(&entry.path()) {
                let _ = fs::remove_dir_all(entry.path());
            }
        }
        Ok(())
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    const OLD: &str = "158.0.1.9";
    const NEW: &str = "159.0.1.10";

    #[test]
    fn weekly_checks_reject_replays_and_recover_from_clock_changes() {
        let s = State { active: OLD.into(), checked: 100, ..Default::default() };
        assert!(s.due(90));
        assert!(!s.due(100 + WEEK - 1));
        assert!(s.due(100 + WEEK));
        assert!(!s.accepts(OLD));
        assert!(!s.accepts("157.9.9.9"));
        assert!(s.accepts(NEW));
    }

    fn populate(root: &Path, versions: &[&str]) {
        for v in versions {
            let dir = root.join(v);
            fs::create_dir_all(&dir).unwrap();
            for name in ["msedgewebview2.exe", "msedge.dll", "icudtl.dat"] {
                fs::write(dir.join(name), b"x").unwrap();
            }
            fs::write(dir.join("complete.json"), br#"{"msedgewebview2.exe":1,"msedge.dll":1,"icudtl.dat":1}"#).unwrap();
        }
    }

    #[test]
    fn failed_then_successful_trial_reclaims_only_unused_runtimes() {
        let root = std::env::temp_dir().join(format!("oc-runtime-prune-{}", std::process::id()));
        let third = "160.0.2.1";
        populate(&root, &[OLD, NEW, "personal"]);
        fs::create_dir_all(root.join("1.2.3.4")).unwrap();
        let mut s = State { active: OLD.into(), pending: NEW.into(), ..Default::default() };
        assert_eq!(s.select(&root).unwrap().unwrap(), NEW);
        let mut s = State::load(&root);
        assert_eq!(s.select(&root).unwrap().unwrap(), OLD);
        s.confirm(&root, OLD).unwrap();
        assert!(!root.join(NEW).exists());
        assert!(!s.accepts(NEW));
        populate(&root, &[third, NEW]); // a leftover from a previous install
        s.pending = third.into();
        s.confirm(&root, OLD).unwrap();
        assert_eq!(s.select(&root).unwrap().unwrap(), third);
        s.confirm(&root, third).unwrap();
        assert!(!root.join(NEW).exists());
        for kept in [OLD, third, "personal", "1.2.3.4"] {
            assert!(root.join(kept).is_dir());
        }
        fs::remove_dir_all(root).unwrap();
    }

    #[test]
    fn unconfirmed_trials_and_damaged_installs_revert() {
        let root = std::env::temp_dir().join(format!("oc-runtime-trial-{}", std::process::id()));
        populate(&root, &[OLD, NEW]);
        let mut s = State { active: OLD.into(), pending: NEW.into(), ..Default::default() };
        assert_eq!(s.select(&root).unwrap().unwrap(), NEW);
        let mut restarted = State::load(&root);
        assert_eq!(restarted.select(&root).unwrap().unwrap(), OLD);
        assert!(!restarted.accepts(NEW));
        s.confirm(&root, NEW).unwrap();
        let mut s = State::load(&root);
        assert_eq!(s.select(&root).unwrap().unwrap(), NEW);
        fs::remove_file(root.join(NEW).join("icudtl.dat")).unwrap();
        assert_eq!(s.select(&root).unwrap().unwrap(), OLD);
        assert!(!State::load(&root).accepts(NEW));
        fs::write(root.join("state.json"), br#"{"active":"../bad","pending":"C:/bad"}"#).unwrap();
        assert!(State::load(&root).select(&root).unwrap().is_none());
        fs::remove_dir_all(root).unwrap();
    }
}
