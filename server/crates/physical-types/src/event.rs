//! The stored event log. Rows are appended and never changed.
//!
//! The rule that reconciles "replayable events" with "no migrations" (`physical-tools/server-v0-defaults.md`):
//! 1. **Append only, additive only.** A variant's fields are never removed, renamed or retyped. New fields are
//!    `Option` or `#[serde(default)]`. A real breaking change is a *new variant* written from then on; the old
//!    variant stays in the enum forever and is still readable.
//! 2. **Old rows are read as they were written.** Anything that wants the newer shape upcasts in memory when it
//!    reads; the database is never rewritten.
//! 3. **Unknown rows are kept, not rejected.** A row whose type this build does not know decodes to
//!    [`Event::Unknown`], so an older server can read a log a newer one wrote.
//!
//! Each row stores `type` (the variant tag) and `v` (the schema version of that variant, `1` until a variant
//! changes shape additively and wants to say so) next to the JSON body.

use crate::device::{DeviceInfo, DeviceStatus};
use crate::filament::{PrintReach, PrintUse, Spool};
use crate::ids::*;
use crate::printing::{PrintRequest, PrintRequestState, ScheduledStart};
use schemars::JsonSchema;
use serde::{Deserialize, Serialize};

#[derive(Clone, Debug, PartialEq, Serialize, Deserialize, JsonSchema)]
#[serde(tag = "type", rename_all = "snake_case")]
#[allow(clippy::large_enum_variant)] // the stored shape; boxing variants would change the public type
pub enum Event {
    // ---- server -------------------------------------------------------------------------------------------
    ServerStarted {
        version: String,
    },

    // ---- devices ------------------------------------------------------------------------------------------
    DeviceRegistered {
        device: DeviceInfo,
    },
    DeviceRemoved {
        device_id: DeviceId,
    },
    /// Logged on *change of state*, not on every progress tick (ticks are live only, via the stream).
    DeviceStateChanged {
        status: DeviceStatus,
    },

    // ---- print requests -----------------------------------------------------------------------------------
    PrintRequestFiled {
        request: PrintRequest,
    },
    PrintRequestMoved {
        request_id: PrintRequestId,
        to: PrintRequestState,
        reason: Option<String>,
        by: Actor,
    },

    /// The order of the queue changed. `order` lists the request ids, first to print first.
    PrintQueueReordered {
        order: Vec<PrintRequestId>,
        /// The order before, so a listener can tell what moved. Empty in rows written before it was recorded.
        #[serde(default)]
        previous: Vec<PrintRequestId>,
    },

    /// A person confirmed the bed is clear for a start later on. Replaces an earlier one for the same printer.
    PrintStartScheduled {
        start: ScheduledStart,
    },
    /// A scheduled start was dropped without starting. A start that happens needs no row: the request moving on
    /// ends the schedule.
    PrintStartUnscheduled {
        device_id: DeviceId,
        request_id: PrintRequestId,
        reason: String,
    },

    /// How far a running print is, logged every few percent, so that a restart of the server does not lose it.
    PrintProgressed {
        request_id: PrintRequestId,
        reach: PrintReach,
    },

    // ---- filament -----------------------------------------------------------------------------------------
    SpoolAdded {
        spool: Spool,
    },
    SpoolLoaded {
        spool_id: SpoolId,
        device_id: Option<DeviceId>,
    },
    /// Only in logs from before 2026-12-24: the sliced weight of a finished print, deducted from the spool.
    FilamentUsed {
        spool_id: SpoolId,
        grams: f32,
        request_id: Option<PrintRequestId>,
    },
    /// What a print used, however it ended. Written just before the print moves to its last state, also when no spool
    /// is recorded in the printer. The grams are deducted from the spool.
    PrintFilamentUsed {
        usage: PrintUse,
    },
    /// The grams left on a spool were set by hand, replacing the estimate.
    SpoolWeighed {
        spool_id: SpoolId,
        remaining_g: f32,
        /// The balance it replaced.
        previous_g: f32,
        /// How it was found, in the person's words.
        note: Option<String>,
        by: Actor,
    },
    SpoolRemoved {
        spool_id: SpoolId,
    },

    /// A row whose type this build does not know. Never written; only produced when reading.
    #[serde(skip)]
    Unknown {
        type_name: String,
        v: u32,
        data: serde_json::Value,
    },
}

/// Who caused a change. Lets the log show that a person, not an agent, armed a print.
#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
#[serde(tag = "kind", rename_all = "snake_case")]
pub enum Actor {
    Person,
    /// An agent, through the MCP endpoint. Agents have no identity beyond "an agent".
    Agent,
    System,
}

/// A row as it sits in the log.
#[derive(Clone, Debug, PartialEq, Serialize, Deserialize, JsonSchema)]
pub struct StoredEvent {
    /// Global, gap-free order.
    pub seq: i64,
    pub ts: Ts,
    pub stream: StreamId,
    pub event: Event,
}

impl Event {
    /// The variant tag, as stored in the `type` column.
    pub fn type_name(&self) -> String {
        match self {
            Event::Unknown { type_name, .. } => type_name.clone(),
            other => serde_json::to_value(other)
                .ok()
                .and_then(|v| v.get("type").and_then(|t| t.as_str().map(String::from)))
                .unwrap_or_default(),
        }
    }

    /// The schema version written with a new row. Bump a variant's version only when it gains fields.
    pub fn version(&self) -> u32 {
        1
    }

    /// The JSON body to store (the whole event, tag included).
    pub fn to_json(&self) -> serde_json::Value {
        match self {
            Event::Unknown { data, .. } => data.clone(),
            other => serde_json::to_value(other).expect("events always serialize"),
        }
    }

    /// Read a stored row. Never fails on an unknown type: it becomes [`Event::Unknown`].
    pub fn decode(type_name: &str, v: u32, data: serde_json::Value) -> Event {
        match serde_json::from_value::<Event>(data.clone()) {
            Ok(e) => e,
            Err(_) => Event::Unknown {
                type_name: type_name.to_string(),
                v,
                data,
            },
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn round_trips_through_type_and_body() {
        let e = Event::SpoolLoaded {
            spool_id: SpoolId::new(),
            device_id: None,
        };
        let back = Event::decode(&e.type_name(), e.version(), e.to_json());
        assert_eq!(e, back);
        assert_eq!(e.type_name(), "spool_loaded");
    }

    #[test]
    fn unknown_rows_are_kept_not_rejected() {
        let data = serde_json::json!({"type": "from_the_future", "x": 1});
        let e = Event::decode("from_the_future", 3, data.clone());
        assert_eq!(e.type_name(), "from_the_future");
        assert_eq!(e.to_json(), data);
    }
}
