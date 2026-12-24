//! What clients see. Versioned: the server exposes several versions side by side and each client picks one it
//! supports (`GET /api/versions`). A new version changes these types and their routes, never stored data.

use crate::device::{DeviceInfo, DeviceStatus, PrinterState};
use crate::event::StoredEvent;
use crate::filament::Spool;
use crate::ids::*;
use crate::printing::{PrintRequest, ScheduledStart};
use schemars::JsonSchema;
use serde::{Deserialize, Serialize};

/// Versions this build serves, oldest first.
pub const SUPPORTED_VERSIONS: &[&str] = &["v1"];

#[derive(Clone, Debug, PartialEq, Serialize, Deserialize, JsonSchema)]
pub struct VersionsResponse {
    pub server_version: String,
    pub supported: Vec<String>,
}

/// `GET /health`. The same for every API version, so any client can always read it.
#[derive(Clone, Debug, PartialEq, Serialize, Deserialize, JsonSchema)]
pub struct Health {
    pub ok: bool,
    pub server_version: String,
    pub uptime_s: u64,
    /// Highest event sequence number in the log.
    pub event_seq: i64,
    pub devices: Vec<DeviceHealth>,
    pub print_requests_waiting: u32,
    /// Free disk space under the data directory, bytes.
    pub disk_free_bytes: Option<u64>,
    /// Problems worth showing in a client, e.g. "worker python is missing".
    pub warnings: Vec<String>,
}

#[derive(Clone, Debug, PartialEq, Serialize, Deserialize, JsonSchema)]
pub struct DeviceHealth {
    pub device_id: DeviceId,
    pub name: String,
    pub reachable: bool,
}

/// v1 request and response bodies.
pub mod v1 {
    use super::*;

    #[derive(Clone, Debug, Serialize, Deserialize, JsonSchema)]
    pub struct DeviceView {
        pub info: DeviceInfo,
        pub status: DeviceStatus,
    }

    /// The person starts the next queued print. `bed_clear` and `filament_loaded` must both be `true`: the server
    /// refuses otherwise. This is the only way a real print starts.
    #[derive(Clone, Debug, Serialize, Deserialize, JsonSchema)]
    pub struct StartPrint {
        pub bed_clear: bool,
        pub filament_loaded: bool,
        /// Run the printer's full bed leveling first. A per-print choice, off by default.
        #[serde(default)]
        pub level_bed: bool,
    }

    #[derive(Clone, Debug, Serialize, Deserialize, JsonSchema)]
    pub struct AddSpool {
        pub material: String,
        pub color: String,
        pub brand: Option<String>,
        pub diameter_mm: Option<f32>,
        pub initial_g: f32,
    }

    /// The person says how much filament is left on a spool.
    #[derive(Clone, Debug, Serialize, Deserialize, JsonSchema)]
    pub struct SetSpoolWeight {
        /// Grams of filament, without the spool itself.
        pub remaining_g: f32,
        /// How it was found, e.g. "weighed".
        #[serde(default)]
        pub note: Option<String>,
    }

    #[derive(Clone, Debug, Serialize, Deserialize, JsonSchema)]
    pub struct QueueView {
        /// Requests waiting to print, in print order.
        pub queue: Vec<PrintRequest>,
        /// Requests being sent to a printer or printing.
        #[serde(default)]
        pub active: Vec<PrintRequest>,
        /// Starts a person confirmed for later, at most one per printer.
        #[serde(default)]
        pub scheduled: Vec<ScheduledStart>,
        /// Queued requests whose file is on their printer, so a person can start them on its screen.
        #[serde(default)]
        pub on_printer: Vec<PrintRequestId>,
    }

    /// Whether a printer can take a job, and what it is doing or would do next. From the print manager.
    #[derive(Clone, Debug, PartialEq, Serialize, Deserialize, JsonSchema)]
    pub struct DeviceAvailability {
        pub device_id: DeviceId,
        pub state: PrinterState,
        /// A person could start the next queued print here now: the printer accepts a job and none is armed
        /// or running on it. (Whether the bed is clear is still the person's call.)
        pub available: bool,
        /// The request that is armed or running on it.
        pub current: Option<PrintRequest>,
        /// The first request for this printer in the queue.
        pub next: Option<PrintRequest>,
        /// Requests waiting for this printer.
        pub queued: u32,
        pub loaded_spool: Option<Spool>,
        /// Something a person should look at, e.g. the printer has been offline for minutes during a print.
        pub attention: Option<String>,
    }

    #[derive(Clone, Debug, Serialize, Deserialize, JsonSchema)]
    pub struct SpoolList {
        pub spools: Vec<Spool>,
    }

    /// One WebSocket message on `GET /v1/stream?after=<seq>`: either a logged event or a live-only tick.
    #[derive(Clone, Debug, Serialize, Deserialize, JsonSchema)]
    #[serde(tag = "type", rename_all = "snake_case")]
    #[allow(clippy::large_enum_variant)] // sent once and dropped; boxing would change the public shape
    pub enum StreamMessage {
        Event {
            event: StoredEvent,
        },
        /// Live printer status (progress ticks are not logged).
        DeviceStatus {
            status: DeviceStatus,
        },
        /// The server dropped messages for a slow client; reconnect with `after` to catch up from the log.
        Lagged {
            missed: u64,
        },
    }

    #[derive(Clone, Debug, Serialize, Deserialize, JsonSchema)]
    pub struct ApiError {
        pub error: String,
        pub code: String,
    }
}

#[cfg(test)]
mod tests {
    use super::v1::StartPrint;

    #[test]
    fn start_print_without_level_bed_still_reads() {
        // `level_bed` was added after clients existed; a body without it means "no full leveling".
        let body = serde_json::json!({"bed_clear": true, "filament_loaded": true});
        let s: StartPrint = serde_json::from_value(body).unwrap();
        assert!(s.bed_clear && s.filament_loaded && !s.level_bed);
    }
}
