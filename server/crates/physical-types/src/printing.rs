//! Print requests: an agent files one into the shared queue, a person starts it (bed clear), the printer runs.
//!
//! There is one queue and one decision. Being queued permits nothing: a print starts only when a person says the
//! bed is clear and the filament is loaded.

use crate::ids::*;
use schemars::JsonSchema;
use serde::{Deserialize, Serialize};
use std::collections::BTreeMap;

#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash, Serialize, Deserialize, JsonSchema)]
#[serde(rename_all = "snake_case")]
pub enum PrintRequestState {
    /// The agent is still assembling it.
    Drafted,
    /// In the shared print queue, waiting for a person to start it. Logs from before 2026-12-19 have two states
    /// here: filed requests waited outside the queue for an approval.
    #[serde(alias = "awaiting_review", alias = "approved")]
    Queued,
    /// The person said the bed is clear and the filament is loaded; the job is being sent.
    Armed,
    Running,
    Done,
    Failed,
    /// Only in logs from before 2026-12-19: a person said no. Now a print is taken out of the queue (`Cancelled`).
    Declined,
    /// Withdrawn by the agent or the person before it ran, or stopped while running.
    Cancelled,
    /// Only in logs from before 2026-12-19: nobody answered in time. The queue keeps a print until it is taken out.
    Expired,
}

impl PrintRequestState {
    pub fn is_terminal(self) -> bool {
        use PrintRequestState::*;
        matches!(self, Done | Failed | Declined | Cancelled | Expired)
    }

    /// The only allowed moves. Everything else is refused by the print manager.
    pub fn can_become(self, next: PrintRequestState) -> bool {
        use PrintRequestState::*;
        matches!(
            (self, next),
            (Drafted, Queued)
                | (Drafted, Cancelled)
                | (Queued, Armed)
                | (Queued, Cancelled)
                | (Armed, Running)
                | (Armed, Queued) // nothing was started; a person has to confirm again
                | (Armed, Failed) // the printer may or may not have started it
                | (Armed, Cancelled)
                | (Running, Done)
                | (Running, Failed)
                | (Running, Cancelled)
        )
    }
}

/// The standardized key values at the top of every request.
#[derive(Clone, Debug, PartialEq, Serialize, Deserialize, JsonSchema)]
pub struct PrintSummary {
    pub weight_g: f32,
    pub time_s: u32,
    pub layers: u32,
    pub material: String,
    pub nozzle_c: f32,
    pub bed_c: f32,
    /// Slicer preset family and the names the requester picked, e.g. `quality: standard`.
    pub preset_family: String,
    /// Every other slicer setting that matters, as name → value.
    #[serde(default)]
    pub settings: BTreeMap<String, String>,
    /// Width, depth and height of what the G-code prints, from its extruding moves. `None` in requests filed before
    /// it was recorded.
    #[serde(default)]
    pub size_mm: Option<[f32; 3]>,
}

#[derive(Clone, Debug, PartialEq, Serialize, Deserialize, JsonSchema)]
pub struct PrintRequest {
    pub id: PrintRequestId,
    pub device_id: DeviceId,
    /// What the requester says this print is for.
    pub title: String,
    /// What the sliced file is called on the printer, without `.gcode`; unique there. `None` on requests filed
    /// before 2026-12-19, whose file is named after the title.
    #[serde(default)]
    pub file_name: Option<String>,
    pub note: String,
    /// The designed model, for the 3D preview.
    pub model: Option<BlobRef>,
    /// The sliced file that will be sent. What prints is exactly what was filed: the queue checks its hash.
    pub gcode: BlobRef,
    pub summary: PrintSummary,
    /// The spool the person is expected to have loaded.
    pub spool_id: Option<SpoolId>,
    /// The person asked for a time-lapse of this print, recorded by the printer's camera.
    #[serde(default)]
    pub time_lapse: bool,
    pub state: PrintRequestState,
    pub created: Ts,
    pub updated: Ts,
    /// Why it ended badly or was cancelled. On a queued request: why its last start did not happen.
    pub reason: Option<String>,
}

/// The longest name a file may be given for the printer, so its screen can show it in full.
pub const MAX_FILE_NAME: usize = 32;

/// Words that say nothing about what a part is. A name made only of these is refused.
const EMPTY_WORDS: &[&str] = &[
    "a", "cad", "copy", "draft", "file", "final", "fixed", "gcode", "model", "new", "object",
    "output", "part", "print", "reprint", "stl", "temp", "test", "the", "tmp", "untitled",
    "version",
];

/// Whether `name` is a clean file name for the printer: what is wrong with it, if not.
pub fn check_file_name(name: &str) -> Result<(), String> {
    if name.is_empty() || name.len() > MAX_FILE_NAME {
        return Err(format!("it must be 1 to {MAX_FILE_NAME} characters"));
    }
    let clean = |w: &str| {
        !w.is_empty()
            && w.chars()
                .all(|c| c.is_ascii_lowercase() || c.is_ascii_digit())
    };
    if !name.split('-').all(clean) {
        return Err(
            "use only lowercase letters and digits, words joined by single hyphens, no extension"
                .into(),
        );
    }
    let says_something = |w: &str| {
        let version = w.strip_prefix('v').unwrap_or(w);
        !version.chars().all(|c| c.is_ascii_digit()) && !EMPTY_WORDS.contains(&w)
    };
    if !name.split('-').any(says_something) {
        return Err("it does not say what the part is".into());
    }
    Ok(())
}

impl PrintRequest {
    /// The name the sliced file has on the printer. A person reads it on the printer's screen, and it lets the
    /// server recognize a job started there.
    pub fn printer_file(&self) -> String {
        if let Some(name) = &self.file_name {
            return format!("{name}.gcode");
        }
        let words: String = self
            .title
            .chars()
            .map(|c| {
                if c.is_ascii_alphanumeric() {
                    c.to_ascii_lowercase()
                } else {
                    ' '
                }
            })
            .collect();
        let mut name = words.split_whitespace().collect::<Vec<_>>().join("-");
        name.truncate(40);
        let name = name.trim_end_matches('-');
        let name = if name.is_empty() { "print" } else { name };
        let id: Vec<char> = self.id.as_str().chars().collect();
        let tail: String = id[id.len().saturating_sub(6)..].iter().collect();
        format!("{name}-{tail}.gcode")
    }
}

/// A start a person confirmed for later: "the bed is clear, but do not print before `at`".
#[derive(Clone, Debug, PartialEq, Serialize, Deserialize, JsonSchema)]
pub struct ScheduledStart {
    pub device_id: DeviceId,
    /// The one request the person confirmed. Reordering the queue does not change what starts.
    pub request_id: PrintRequestId,
    pub at: Ts,
    pub level_bed: bool,
}

#[cfg(test)]
mod tests {
    use super::PrintRequestState::*;
    use super::check_file_name;
    #[test]
    fn nothing_skips_a_person() {
        // Filing only queues. A queued request runs only after a person armed it.
        assert!(!Drafted.can_become(Armed));
        assert!(!Drafted.can_become(Running));
        assert!(!Queued.can_become(Running));
        // A start that did not happen goes back to waiting for a person.
        assert!(Armed.can_become(Queued) && !Running.can_become(Queued));
        assert!(Queued.can_become(Armed) && Armed.can_become(Running) && Running.can_become(Done));
    }
    #[test]
    fn states_of_old_logs_read_as_queued() {
        for old in ["awaiting_review", "approved", "queued"] {
            let state: super::PrintRequestState = serde_json::from_value(old.into()).unwrap();
            assert_eq!(state, Queued, "{old}");
        }
        assert_eq!(serde_json::to_value(Queued).unwrap(), "queued");
    }
    #[test]
    fn file_names_are_short_plain_and_say_what_the_part_is() {
        for ok in ["a8-front", "phone-stand", "hook", "a8-fit-test", "gear-20t"] {
            assert_eq!(check_file_name(ok), Ok(()), "{ok}");
        }
        for bad in [
            "",
            "A8-front",
            "a8 front",
            "a8_front",
            "a8--front",
            "-a8",
            "a8-front.gcode",
            "../a8",
            "h\u{e4}ken",
            "part",
            "v",
            "final-v2",
            "test-print-3",
            "a8-race-front-module-only-ballast-pockets",
        ] {
            assert!(check_file_name(bad).is_err(), "{bad}");
        }
    }
    #[test]
    fn terminal_states_are_final() {
        for t in [Done, Failed, Declined, Cancelled, Expired] {
            assert!(t.is_terminal());
            for n in [
                Drafted, Queued, Armed, Running, Done, Failed, Declined, Cancelled, Expired,
            ] {
                assert!(!t.can_become(n), "{t:?} -> {n:?}");
            }
        }
    }
}
