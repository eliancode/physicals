//! The device standard: what every appliance reports, whatever it is. Printers first.

use crate::ids::{DeviceId, Ts};
use schemars::JsonSchema;
use serde::{Deserialize, Serialize};

#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash, Serialize, Deserialize, JsonSchema)]
#[serde(rename_all = "snake_case")]
pub enum DeviceKind {
    Printer,
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
pub struct DeviceInfo {
    pub id: DeviceId,
    pub kind: DeviceKind,
    /// The driver that runs it: `elegoo-cc2`, or a plugin's id.
    pub driver: String,
    pub name: String,
    /// Free-form model line, e.g. `Elegoo Centauri Carbon 2`.
    pub model: String,
}

/// One state vocabulary for every printer, mapped from each driver's own codes.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Serialize, Deserialize, JsonSchema)]
#[serde(rename_all = "snake_case")]
pub enum PrinterState {
    /// The server cannot reach it.
    Offline,
    /// Ready for a job.
    Idle,
    /// Preparing a print (heating, homing or leveling), not a standalone file upload.
    Preparing,
    Printing,
    Paused,
    /// A job just ended; the bed may still need clearing.
    Finished,
    Error,
    /// Doing something else (file upload, filament load, calibration, firmware update).
    Busy,
}

#[derive(Clone, Debug, PartialEq, Serialize, Deserialize, JsonSchema)]
pub struct DeviceStatus {
    pub device_id: DeviceId,
    pub state: PrinterState,
    pub ts: Ts,
    /// 0.0..=1.0 while a job runs.
    pub progress: Option<f32>,
    pub layer: Option<u32>,
    pub total_layers: Option<u32>,
    pub remaining_s: Option<u32>,
    pub nozzle_c: Option<f32>,
    pub bed_c: Option<f32>,
    /// File the printer is working on.
    pub job_file: Option<String>,
    /// A `Finished` job was stopped rather than completed. Absent on older devices and events.
    #[serde(default, skip_serializing_if = "std::ops::Not::not")]
    pub job_cancelled: bool,
    /// Human-readable detail (an error text, "filament runout").
    pub message: Option<String>,
}

impl DeviceStatus {
    pub fn offline(device_id: DeviceId) -> Self {
        Self {
            device_id,
            state: PrinterState::Offline,
            ts: Ts::now(),
            progress: None,
            layer: None,
            total_layers: None,
            remaining_s: None,
            nozzle_c: None,
            bed_c: None,
            job_file: None,
            job_cancelled: false,
            message: None,
        }
    }
    /// Whether a new job could be sent now. (Whether the bed is clear is a person's call, not the printer's.)
    pub fn accepts_job(&self) -> bool {
        matches!(self.state, PrinterState::Idle | PrinterState::Finished)
    }
}

fn is_zero_origin(o: &[f32; 2]) -> bool {
    o[0] == 0.0 && o[1] == 0.0
}

/// What a printer can do, so the print manager and the slicer tool pick presets and limits per device.
#[derive(Clone, Debug, PartialEq, Serialize, Deserialize, JsonSchema)]
pub struct PrinterProfile {
    /// Build volume in mm: x, y, z.
    pub bed_mm: [f32; 3],
    /// Minimum X/Y coordinate of the bed in mm. `[0, 0]` for front-left origin beds; negative for center-origin
    /// beds (e.g. `[-110, -110]` on a 220x220 Flashforge Adventurer 5M).
    #[serde(default, skip_serializing_if = "is_zero_origin")]
    pub bed_origin: [f32; 2],
    pub nozzle_mm: f32,
    /// Slicer preset family, e.g. `elegoo-cc2`.
    pub preset_family: String,
    pub materials: Vec<String>,
    /// The printer can record a time-lapse of a print and the server can fetch the clip.
    #[serde(default)]
    pub time_lapse: bool,
}
