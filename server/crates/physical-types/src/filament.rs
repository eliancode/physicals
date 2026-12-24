//! Spools, and what the log keeps about them so a balance can always be worked out again.

use crate::event::Actor;
use crate::ids::{DeviceId, PrintRequestId, SpoolId, Ts};
use schemars::JsonSchema;
use serde::{Deserialize, Serialize};

#[derive(Clone, Debug, PartialEq, Serialize, Deserialize, JsonSchema)]
pub struct Spool {
    pub id: SpoolId,
    /// `PLA`, `PETG`, `ABS`, `ASA`, `TPU`, `PLA-CF`, ...
    pub material: String,
    pub color: String,
    pub brand: Option<String>,
    pub diameter_mm: f32,
    /// Filament weight when new, grams (net, without the spool).
    pub initial_g: f32,
    /// Estimated grams left: what a person last weighed (or `initial_g`), less what every print since then used.
    pub remaining_g: f32,
    /// The printer it is loaded in, if any.
    pub loaded_in: Option<DeviceId>,
}

impl Spool {
    /// Whether `grams` more fit on this spool, with a 10 g safety margin.
    pub fn has_enough_for(&self, grams: f32) -> bool {
        self.remaining_g >= grams + 10.0
    }
}

/// How far a print got, as the printer reported it.
#[derive(Clone, Copy, Debug, Default, PartialEq, Serialize, Deserialize, JsonSchema)]
pub struct PrintReach {
    /// The layer it was working on.
    pub layer: Option<u32>,
    pub total_layers: Option<u32>,
    /// 0.0..=1.0. Printers count this in their own way, often by time.
    pub progress: Option<f32>,
}

impl PrintReach {
    /// The further of two reports about the same print.
    pub fn further(self, other: Self) -> Self {
        Self {
            layer: self.layer.max(other.layer),
            total_layers: other.total_layers.or(self.total_layers),
            progress: match (self.progress, other.progress) {
                (Some(a), Some(b)) => Some(a.max(b)),
                (a, b) => a.or(b),
            },
        }
    }

    /// Roughly how much of the print this is, 0.0..=1.0. `None` when nothing was reported.
    pub fn share(&self) -> Option<f32> {
        match (self.layer, self.total_layers) {
            (Some(layer), Some(total)) if total > 0 => Some((layer as f32 / total as f32).min(1.0)),
            _ => self.progress,
        }
    }
}

/// What the grams of a print were worked out from, best first.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
#[serde(rename_all = "snake_case")]
pub enum UseBasis {
    /// It finished: the sliced weight.
    WholePrint,
    /// It ended early: what its G-code extrudes up to the layer it reached.
    Layer,
    /// It ended early and only a percentage is known: that share of the sliced weight. Rough.
    Progress,
    /// It ended early and nothing says how far it got. Nothing is deducted.
    Unknown,
}

/// The filament one print used, with the facts it was worked out from. The sliced weight and the G-code are in the
/// print request, which the log also keeps.
#[derive(Clone, Debug, PartialEq, Serialize, Deserialize, JsonSchema)]
pub struct PrintUse {
    pub request_id: PrintRequestId,
    pub device_id: DeviceId,
    /// The spool recorded in the printer when the print ended. `None`: no spool was recorded, so none was charged.
    pub spool_id: Option<SpoolId>,
    pub reach: PrintReach,
    pub basis: UseBasis,
    /// `None` when `basis` is `unknown`.
    pub grams: Option<f32>,
}

/// One line of a spool's history.
#[derive(Clone, Debug, PartialEq, Serialize, Deserialize, JsonSchema)]
pub struct SpoolEntry {
    pub ts: Ts,
    #[serde(flatten)]
    pub change: SpoolChange,
    /// The recorded balance after this line, grams.
    pub remaining_g: f32,
}

#[derive(Clone, Debug, PartialEq, Serialize, Deserialize, JsonSchema)]
#[serde(tag = "kind", rename_all = "snake_case")]
pub enum SpoolChange {
    Added {
        initial_g: f32,
    },
    Loaded {
        device_id: DeviceId,
    },
    Unloaded,
    Print {
        request_id: Option<PrintRequestId>,
        title: Option<String>,
        /// What was deducted when it ended. `None`: nothing was, because it was not known (or, before stopped
        /// prints were charged, not worked out).
        grams: Option<f32>,
        /// Worked out again now, from the G-code and the logged facts. `None` when they do not say.
        recalculated_g: Option<f32>,
        /// `None` on lines written before it was recorded.
        basis: Option<UseBasis>,
        reach: Option<PrintReach>,
    },
    /// The balance was set by hand.
    Weighed {
        previous_g: f32,
        note: Option<String>,
        by: Actor,
    },
    Removed,
}

/// Everything the log says about one spool, oldest first.
#[derive(Clone, Debug, PartialEq, Serialize, Deserialize, JsonSchema)]
pub struct SpoolHistory {
    /// As recorded now, or as it was when it was removed.
    pub spool: Spool,
    pub entries: Vec<SpoolEntry>,
    /// The balance worked out again: the last weighing (or the weight when new), less `recalculated_g` of every print
    /// since. A print that cannot be worked out again counts with the grams deducted then.
    pub recalculated_g: f32,
    /// Prints since the last weighing whose use nobody knows. Each makes the real balance lower than the figure.
    pub unknown_prints: u32,
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn the_further_report_wins_and_a_missing_one_changes_nothing() {
        let a = PrintReach {
            layer: Some(10),
            total_layers: Some(100),
            progress: Some(0.3),
        };
        let reset = PrintReach {
            layer: Some(0),
            total_layers: Some(100),
            progress: Some(0.0),
        };
        assert_eq!(a.further(reset), a);
        assert_eq!(a.further(PrintReach::default()), a);
        assert_eq!(PrintReach::default().further(a), a);
        assert_eq!(a.share(), Some(0.1));
        assert_eq!(PrintReach::default().share(), None);
    }
}
