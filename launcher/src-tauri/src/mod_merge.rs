//! The merged mod (Fateloom, github.com/xinthefreefallxai/Fateloom, crate `fateloom`): before each Play, a merged mod the player made (`00-Merged`, or `zz-Merged` with
//! [fs] mod_priority = last) is made again when the mods changed since: a mod or a code mod switched off in its mod.ini, a DLL or its
//! settings updated, a RomFS file changed. Code mods' table edits are captured first with `ObeliskChamber.exe --capture-edits`, and the
//! picks the player made for conflicts are kept. Nothing is made when there is no merged mod: merging is the player's choice.
//! A failure never stops the game: the game itself skips the DLL edits a merged mod holds and says on screen when it is out of date.

use std::path::{Path, PathBuf};
use std::sync::Mutex;

use fateloom::folder::{adopt_other_name, refresh, Dump, Refresh};

/// Where the merge's inputs are, set by Play before the game starts.
#[derive(Clone, Debug)]
pub struct MergeJob {
    pub romfs: PathBuf,
    pub patch: Option<PathBuf>,
    pub mods: PathBuf,
    pub first_wins: bool,
    /// The capture folder: beside the mods folder, never inside it.
    pub capture: PathBuf,
}

static JOB: Mutex<Option<MergeJob>> = Mutex::new(None);

pub fn set_job(job: Option<MergeJob>) {
    *JOB.lock().unwrap() = job;
}

/// The job for this game folder as Play sees it.
pub fn job_for(p: &crate::setup::Paths) -> MergeJob {
    let last = crate::mods::game_setting(&p.game_dir, "fs", "mod_priority").map(|s| s == "last").unwrap_or(false);
    MergeJob { romfs: p.romfs.clone(), patch: p.romfs_patch.clone(), mods: p.mods(), first_wins: !last, capture: p.game_dir.join("mod_edits_capture") }
}

/// Runs the refresh for the job Play set. `exe` is used to capture code mods' edits only when the game runs natively (`native`): under a
/// Linux runner the capture would need that runner, so the merge is made from the data mods and the game runs the code mods' edits
/// as usual. The capture runs in `game_dir`, where the game runs (its ObeliskChamber.ini names the mods and RomFS). Returns a line for the log, or None when there was nothing to do.
pub fn before_play(exe: &Path, game_dir: &Path, native: bool) -> Option<String> {
    let job = JOB.lock().unwrap().clone()?;
    let out = if job.first_wins { "00-Merged" } else { "zz-Merged" };
    let dump = Dump::new(&job.romfs, job.patch.as_deref());
    // [fs] mod_priority changed since the merge: the merged mod made under the other name is taken over and made again
    if let Err(e) = adopt_other_name(&job.mods, out) {
        return Some(format!("mods: the merged mod could not be renamed to {out}: {e}"));
    }
    match refresh(&dump, &job.mods, out, job.first_wins, native.then_some((exe, game_dir)), &job.capture) {
        Ok(Refresh::NoMerge) | Ok(Refresh::UpToDate) => None,
        Ok(Refresh::Recorded) => Some(format!("mods: {out} was made before merges kept a record; recorded the mods as they are now")),
        Ok(Refresh::Remade { why, captured, capture_failed, report }) => Some(format!(
            "mods: {out} made again ({why}{}): {} file(s) merged{}",
            if captured { "; code mods' edits captured" } else { "" },
            report.written.len(),
            capture_failed.map(|e| format!("; code mods' edits not captured ({e}), the game runs them itself")).unwrap_or_default()
        )),
        // a merge that stopped part-way has dropped its list of DLL edits, so the game runs them all itself; the next Play tries again
        Err(e) => Some(format!("mods: {out} could not be made again: {e} (the next Play tries again)")),
    }
}
