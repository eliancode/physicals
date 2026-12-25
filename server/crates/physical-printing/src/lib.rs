//! The print manager: print requests, the shared queue, availability and filament.
//!
//! [`PrintManager`] implements [`PrintService`] as a **projection over the event log**. `PrintManager::open`
//! replays the log to rebuild the requests, the queue order and the spools; every change after that is first
//! appended as an event (`PrintRequestFiled`, `PrintRequestMoved` with its `Actor`, `PrintQueueReordered`,
//! `SpoolAdded/Loaded/Weighed/Removed`, `PrintFilamentUsed`, `DeviceStateChanged`) and then applied, so a replay always gives
//! the same state. The one function that applies events is `State::apply`.
//!
//! Rules this crate enforces (and tests):
//! - There is one queue. Filing a request puts it at the end; it stays until a person starts it or it is taken
//!   out. Every move goes through `PrintRequestState::can_become`.
//! - **Who may call what is decided in the tool layer, not here.** Since v1 (2026-12-07) the MCP tools hold the
//!   whole `PrintService`: `start_print` starts, `cancel_print` stops. Both need the `start_print`
//!   capability, which no permission mode grants, and are set to ask every time in the agent's harness, so a person
//!   approves each call. [`AgentPrintPort`] is the narrower door (file, read, take out of the queue) for callers that need no more.
//! - The server starts a print only with `bed_clear && filament_loaded` from a person (`start_next`,
//!   `start_request`, or a `schedule_start` that fires later), on a printer that accepts a job and has none armed
//!   or running, with the request's G-code hash still matching what was filed. One job at a time per printer.
//!   If sending or starting fails the request ends `Failed`; it is never left `Armed`, not even across a restart.
//! - A scheduled start is for one request and one clear bed: it is dropped if the printer starts anything else
//!   first, or if it could not start within [`PrintConfig::schedule_window`] of its time.
//! - The files of queued requests are put on their printer while it is free. A person who starts one on the
//!   printer's screen is recognized by the file name, and the request runs like any other.
//! - Filing a request runs the G-code analysis on the file itself and refuses a failing report. The summary comes
//!   from the report, never from the agent.
//! - When a running job ends, however it ends, deduct what it used from the loaded spool and log
//!   `PrintFilamentUsed` with the facts behind the figure. `spool_history` works a balance out again from the log.
//!
//! The G-code analysis is injected as a [`GcodeAnalyzer`] ([`StockAnalyzer`] calls `physical_gcode::analyze`).
//!
//! Beyond the trait: [`PrintManager::spawn_watchers`] (printer watchers and the queue),
//! [`PrintManager::observe_status`], [`PrintManager::device_availability`],
//! [`PrintManager::list_requests`], [`PrintManager::waiting_count`].

mod agent;
mod analyzer;
mod manager;
mod state;
mod usage;
mod watcher;

#[cfg(test)]
mod tests;
#[cfg(test)]
mod testutil;

pub use agent::AgentPrintPort;
pub use analyzer::{GcodeAnalyzer, StockAnalyzer};
pub use manager::{MAX_SCHEDULE_AHEAD, PrintConfig, PrintManager, validate_schedule_time};
pub use watcher::Watchers;

use async_trait::async_trait;
use physical_types::api::v1::{AddSpool, QueueView};
use physical_types::filament::{Spool, SpoolHistory};
use physical_types::printing::{PrintRequest, ScheduledStart};
use physical_types::*;

pub type Result<T> = std::result::Result<T, PrintError>;

#[derive(Debug, thiserror::Error)]
pub enum PrintError {
    #[error("not found: {0}")]
    NotFound(String),
    #[error("refused: {0}")]
    Refused(String),
    #[error("{0}")]
    Other(String),
}

/// What an agent (through a tool) gives to file a request. The summary is computed by the server, not trusted.
#[derive(Clone, Debug)]
pub struct NewPrintRequest {
    pub device_id: DeviceId,
    pub title: String,
    /// What to call the file on the printer, without `.gcode`. A number is added when the printer has one so named.
    pub file_name: String,
    pub note: String,
    pub model: Option<BlobRef>,
    pub gcode: BlobRef,
    pub material: String,
    pub preset_family: String,
    pub settings: std::collections::BTreeMap<String, String>,
    pub spool_id: Option<SpoolId>,
    /// Record a time-lapse with the printer's camera, because the person asked for one.
    pub time_lapse: bool,
}

#[async_trait]
pub trait PrintService: Send + Sync {
    /// Agent-callable (only through [`AgentPrintPort`]): file a request, which joins the end of the queue. The summary and checks come
    /// from the G-code itself.
    async fn file_request(&self, new: NewPrintRequest) -> Result<PrintRequest>;
    async fn get(&self, id: &PrintRequestId) -> Result<PrintRequest>;
    async fn queue(&self) -> Result<QueueView>;
    /// The request whose sliced file is called `file` on `device_id`, whatever its state: a person can start an old
    /// file again on the printer's screen, and that run belongs to no active request.
    async fn request_of_file(
        &self,
        device_id: &DeviceId,
        file: &str,
    ) -> Result<Option<PrintRequest>>;

    // ---- person-only; the API calls these, no agent tool does ----
    async fn cancel(
        &self,
        id: &PrintRequestId,
        by: physical_types::event::Actor,
    ) -> Result<PrintRequest>;
    async fn reorder(&self, order: Vec<PrintRequestId>) -> Result<()>;
    /// Take a waiting request out of the queue, and its scheduled start with it. Refused in any other state, so
    /// this never stops a print, also not one that started a moment ago.
    async fn remove_from_queue(
        &self,
        id: &PrintRequestId,
        by: physical_types::event::Actor,
    ) -> Result<PrintRequest>;
    /// The person starts the next queued request on `device_id`.
    async fn start_next(
        &self,
        device_id: &DeviceId,
        bed_clear: bool,
        filament_loaded: bool,
        level_bed: bool,
    ) -> Result<PrintRequest>;
    /// The person starts this queued request, wherever it is in the queue.
    async fn start_request(
        &self,
        id: &PrintRequestId,
        bed_clear: bool,
        filament_loaded: bool,
        level_bed: bool,
    ) -> Result<PrintRequest>;
    /// The person says the bed is clear but this queued request must not start before `at`. Replaces an earlier
    /// scheduled start on the same printer.
    async fn schedule_start(
        &self,
        id: &PrintRequestId,
        at: Ts,
        bed_clear: bool,
        filament_loaded: bool,
        level_bed: bool,
    ) -> Result<ScheduledStart>;
    /// Drop a printer's scheduled start. The request stays in the queue. `None` if nothing was scheduled.
    async fn unschedule_start(
        &self,
        device_id: &DeviceId,
        reason: &str,
    ) -> Result<Option<ScheduledStart>>;
    /// Counts how often a printer's bed has been used since the server started. A "bed is clear" that was asked
    /// for at one count is void at another.
    fn bed_uses(&self, device_id: &DeviceId) -> u64;

    // ---- filament ----
    async fn spools(&self) -> Result<Vec<Spool>>;
    async fn add_spool(&self, new: AddSpool) -> Result<Spool>;
    async fn load_spool(&self, spool_id: &SpoolId, device_id: Option<DeviceId>) -> Result<()>;
    /// Set the grams left on a spool by hand. Refused while a print runs from it.
    async fn set_spool_weight(
        &self,
        spool_id: &SpoolId,
        remaining_g: f32,
        note: Option<String>,
        by: physical_types::event::Actor,
    ) -> Result<Spool>;
    /// Everything logged about a spool, also a removed one, with its balance worked out again. Changes nothing.
    async fn spool_history(&self, spool_id: &SpoolId) -> Result<SpoolHistory>;
    async fn remove_spool(&self, spool_id: &SpoolId) -> Result<()>;
}
