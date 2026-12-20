//! The device standard: one abstraction layer over every printer.
//!
//! - the traits below ([`PrinterDevice`], [`DeviceDriver`], [`DeviceLookup`]) are the standard; compiled-in
//!   drivers (`physical-device-cc2`) and plugins implement it;
//! - [`DeviceRegistry`] holds drivers and connected devices and starts the server's configured devices without
//!   letting an unreachable one stop it ([`ReconnectingDevice`]);
//! - [`PluginDriver`] runs an external executable speaking a JSON-lines protocol, so rare printers need no fork
//!   (see `physical-tools/server/docs/device-plugin-protocol.md`);
//! - [`testing`] has a deterministic [`testing::FakePrinter`] for tests in any crate.

use async_trait::async_trait;
use bytes::Bytes;
use physical_types::DeviceId;
use physical_types::device::{DeviceInfo, DeviceStatus, PrinterProfile};
use std::sync::Arc;
use tokio::sync::broadcast;

mod plugin;
mod reconnect;
mod registry;
pub mod testing;
mod util;

pub use plugin::{PROTOCOL_VERSION, PluginConfig, PluginDevice, PluginDriver};
pub use reconnect::{DEFAULT_RETRY_INTERVAL, ReconnectingDevice};
pub use registry::{DeviceConfig, DeviceRegistry, LoadReport};

pub type Result<T> = std::result::Result<T, DeviceError>;

#[derive(Debug, thiserror::Error)]
pub enum DeviceError {
    #[error("device unreachable: {0}")]
    Unreachable(String),
    #[error("device refused: {0}")]
    Refused(String),
    #[error("not supported: {0}")]
    Unsupported(String),
    #[error("device error: {0}")]
    Other(String),
}

#[derive(Clone, Debug, Default)]
pub struct StartOptions {
    /// Run the printer's full bed leveling first. Off by default (per-print choice, never persistent).
    pub level_bed: bool,
    /// Record a time-lapse with the printer's camera. Off unless the person asked for it on this print.
    pub time_lapse: bool,
}

/// The time-lapse a printer holds of one print.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum TimeLapse {
    /// The printer has no recording of that print.
    NotRecorded,
    /// The printer is making the video. Ask again later.
    Rendering,
    /// The video file.
    Ready(Bytes),
}

/// A connected printer. Every driver (compiled in or a plugin) implements this one standard.
#[async_trait]
pub trait PrinterDevice: Send + Sync {
    fn info(&self) -> &DeviceInfo;
    fn profile(&self) -> &PrinterProfile;
    /// Fresh status. An unreachable printer is `Ok(status)` with `PrinterState::Offline`, not an error.
    async fn status(&self) -> Result<DeviceStatus>;
    /// Live status updates (progress ticks included). Not logged; the print manager logs state changes.
    fn subscribe(&self) -> broadcast::Receiver<DeviceStatus>;
    /// Send a file to the printer's storage. Large files must be handled correctly by the driver.
    async fn upload(&self, file_name: &str, data: Bytes) -> Result<()>;
    /// Start a previously uploaded file.
    async fn start(&self, file_name: &str, opts: StartOptions) -> Result<()>;
    async fn pause(&self) -> Result<()>;
    async fn resume(&self) -> Result<()>;
    async fn stop(&self) -> Result<()>;
    /// One still image from the printer's camera, as JPEG bytes. A driver for a printer without a camera the
    /// server can read keeps this default.
    async fn snapshot(&self) -> Result<Bytes> {
        Err(DeviceError::Unsupported(
            "this printer has no camera the server can read".into(),
        ))
    }
    /// The time-lapse of the latest print of `file_name`, for a printer whose profile says `time_lapse`. May make
    /// the printer render the video first, so a driver refuses it while a job runs.
    async fn time_lapse(&self, _file_name: &str) -> Result<TimeLapse> {
        Err(DeviceError::Unsupported(
            "the server cannot get time-lapses from this printer".into(),
        ))
    }
}

/// Creates devices of one kind from a JSON config (`{"host": "...", "access_code_file": "..."}`).
#[async_trait]
pub trait DeviceDriver: Send + Sync {
    /// `elegoo-cc2`, or a plugin's id.
    fn id(&self) -> &str;
    async fn connect(
        &self,
        id: DeviceId,
        name: String,
        config: serde_json::Value,
    ) -> Result<Arc<dyn PrinterDevice>>;
    /// The printer's fixed profile (bed, nozzle, materials) when the driver knows it without connecting. Used while
    /// the printer is offline, so checks still measure against the real bed instead of an empty one.
    fn static_profile(&self) -> Option<PrinterProfile> {
        None
    }
}

/// Lookup used by the print manager and API without knowing about drivers.
pub trait DeviceLookup: Send + Sync {
    fn get(&self, id: &DeviceId) -> Option<Arc<dyn PrinterDevice>>;
    fn list(&self) -> Vec<Arc<dyn PrinterDevice>>;
}
