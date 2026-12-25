//! `PrintManager`: the projection plus the rules. See the crate docs.

use crate::analyzer::GcodeAnalyzer;
use crate::state::State;
use crate::{NewPrintRequest, PrintError, PrintService, Result};
use async_trait::async_trait;
use bytes::Bytes;
use physical_device::{DeviceError, DeviceLookup, PrinterDevice, StartOptions};
use physical_store::{BlobStore, EventStore, StoreError};
use physical_types::api::v1::{AddSpool, DeviceAvailability, QueueView};
use physical_types::device::PrinterState;
use physical_types::event::{Actor, Event};
use physical_types::filament::{PrintReach, Spool, SpoolHistory};
use physical_types::printing::{PrintRequest, PrintRequestState, PrintSummary, ScheduledStart};
use physical_types::*;
use sha2::{Digest, Sha256};
use std::collections::{HashMap, HashSet};
use std::sync::{Arc, Mutex, MutexGuard, Weak};
use std::time::Duration;

/// The furthest ahead a start can be scheduled.
pub const MAX_SCHEDULE_AHEAD: Duration = Duration::from_secs(48 * 60 * 60);

/// Queue automation, timings and thresholds. The defaults are for real printers; tests shrink the timings.
#[derive(Clone, Debug)]
pub struct PrintConfig {
    /// A printer that is offline during a print for less than this is a blip. Past it the printer is
    /// flagged in [`DeviceAvailability::attention`]. Either way the request stays `Running`: being unreachable
    /// is not a failed print, the printer may well be printing on its own.
    pub offline_grace: Duration,
    /// Right after a job starts the printer may still report its old `Idle` or `Finished` for a moment.
    /// Such a report is ignored until the printer has been seen working on the job, or this long has passed.
    pub start_grace: Duration,
    /// When a printer goes `Idle` during a run without ever reporting `Finished`, the job counts as done only
    /// if the last progress seen was at least this (0.0..=1.0).
    pub done_progress: f32,
    /// How often a watcher asks the printer for its status, besides listening to its live updates.
    pub poll_interval: Duration,
    /// How often the supervisor looks for printers that appeared (or went away).
    pub rescan_interval: Duration,
    /// Whether to stage queued files and honor scheduled starts, including ones restored from the log.
    pub queue_automation: bool,
    /// How often due scheduled starts are tried and queued files are put on the printers.
    pub queue_interval: Duration,
    /// How long after its time a scheduled start may still happen. Later than this (the printer was off, the
    /// server was down) it is dropped: the person's "the bed is clear" is too old.
    pub schedule_window: Duration,
    /// How long to wait before trying again to put a file on a printer that did not take it.
    pub stage_retry: Duration,
    /// How long sending the file of a print being started may take. Past it the request goes back to the queue, so
    /// it cannot hold up its printer.
    pub send_timeout: Duration,
}

impl Default for PrintConfig {
    fn default() -> Self {
        Self {
            offline_grace: Duration::from_secs(120),
            start_grace: Duration::from_secs(90),
            done_progress: 0.98,
            poll_interval: Duration::from_secs(10),
            rescan_interval: Duration::from_secs(15),
            queue_automation: true,
            queue_interval: Duration::from_secs(5),
            schedule_window: Duration::from_secs(15 * 60),
            stage_retry: Duration::from_secs(60),
            send_timeout: Duration::from_secs(3 * 60),
        }
    }
}

/// What the watcher knows about a printer right now. In memory only: it is derived from live status, and a
/// restart starts it fresh.
#[derive(Default)]
pub(crate) struct DeviceRuntime {
    pub offline_since: Option<Ts>,
    pub offline_warned: bool,
    pub last_progress: Option<f32>,
    /// The furthest the current print was seen.
    pub reach: PrintReach,
    /// Seen preparing/printing/paused/busy since the current job started.
    pub saw_active: bool,
    /// The last report showed a job on the printer (preparing, printing or paused).
    pub in_job: bool,
    /// See [`PrintService::bed_uses`].
    pub bed_uses: u64,
    /// Why the due scheduled start did not happen at the last try.
    pub start_blocked: Option<String>,
}

pub struct PrintManager {
    /// Itself, for the task a start runs in.
    me: Weak<Self>,
    pub(crate) store: Arc<dyn EventStore>,
    pub(crate) blobs: Arc<dyn BlobStore>,
    pub(crate) devices: Arc<dyn DeviceLookup>,
    analyzer: Arc<dyn GcodeAnalyzer>,
    pub(crate) config: PrintConfig,
    state: Mutex<State>,
    /// Serializes every command (validate, append, apply) so two callers cannot both pass a check against the
    /// same state. Never held while only reading.
    pub(crate) cmd: tokio::sync::Mutex<()>,
    pub(crate) runtime: Mutex<HashMap<DeviceId, DeviceRuntime>>,
    /// Requests whose file was put on their printer since the server started.
    staged: Mutex<HashSet<PrintRequestId>>,
    /// When a failed staging upload may be tried again.
    stage_after: Mutex<HashMap<PrintRequestId, std::time::Instant>>,
    /// One upload at a time per printer.
    uploads: Mutex<HashMap<DeviceId, Arc<tokio::sync::Mutex<()>>>>,
}

pub(crate) fn store_err(e: StoreError) -> PrintError {
    match e {
        StoreError::NotFound(m) => PrintError::NotFound(m),
        other => PrintError::Other(other.to_string()),
    }
}

/// A job is on the printer.
pub(crate) fn has_job(state: PrinterState) -> bool {
    matches!(
        state,
        PrinterState::Preparing | PrinterState::Printing | PrinterState::Paused
    )
}

pub(crate) fn device_err(e: DeviceError) -> PrintError {
    match e {
        DeviceError::Refused(m) => PrintError::Refused(format!("the printer refused: {m}")),
        other => PrintError::Other(other.to_string()),
    }
}

fn refused<T>(msg: impl Into<String>) -> Result<T> {
    Err(PrintError::Refused(msg.into()))
}

fn confirmed(bed_clear: bool, filament_loaded: bool) -> Result<()> {
    if bed_clear && filament_loaded {
        return Ok(());
    }
    refused(
        "a person must confirm the bed is clear and the filament is loaded before a print starts",
    )
}

/// Also used by `start_print` to reject invalid times before anything else happens.
pub fn validate_schedule_time(at: Ts, now: Ts) -> Result<()> {
    if at <= now {
        return refused("the scheduled time is in the past");
    }
    if at.0.saturating_sub(now.0) as u128 > MAX_SCHEDULE_AHEAD.as_millis() {
        return refused(format!(
            "a start can be scheduled at most {} h ahead",
            MAX_SCHEDULE_AHEAD.as_secs() / 3600
        ));
    }
    Ok(())
}

fn check_balance(spool: &Spool, grams: f32) -> Result<()> {
    if !spool.has_enough_for(grams) {
        return refused(format!(
            "spool {} has {:.0} g left; the print needs {grams:.0} g plus a 10 g margin",
            spool.id, spool.remaining_g
        ));
    }
    Ok(())
}

/// The spool recorded in the printer must suit the request.
fn check_filament(st: &State, next: &PrintRequest) -> Result<()> {
    let device_id = &next.device_id;
    if let Some(want) = &next.spool_id {
        match st.spools.get(want) {
            None => {
                return refused(format!(
                    "request {} expects spool {want}, which was removed",
                    next.id
                ));
            }
            Some(s) if s.loaded_in.as_ref() != Some(device_id) => {
                return refused(format!(
                    "request {} expects the {} {} spool ({want}) in this printer; record it with load_spool \
                     first",
                    next.id, s.color, s.material
                ));
            }
            Some(s) => check_balance(s, next.summary.weight_g)?,
        }
    } else if let Some(loaded) = st.spool_in(device_id)
        && !loaded.material.eq_ignore_ascii_case(&next.summary.material)
    {
        return refused(format!(
            "request {} is {} but the spool recorded in this printer is {}",
            next.id, next.summary.material, loaded.material
        ));
    }
    Ok(())
}

fn sha256_hex(data: &[u8]) -> String {
    hex::encode(Sha256::digest(data))
}

impl PrintManager {
    /// Rebuild the state by replaying the whole log, then settle anything a crash left half done.
    pub async fn open(
        store: Arc<dyn EventStore>,
        blobs: Arc<dyn BlobStore>,
        devices: Arc<dyn DeviceLookup>,
        gcode_analyzer: Arc<dyn GcodeAnalyzer>,
    ) -> Result<Arc<Self>> {
        Self::open_with(
            store,
            blobs,
            devices,
            gcode_analyzer,
            PrintConfig::default(),
        )
        .await
    }

    pub async fn open_with(
        store: Arc<dyn EventStore>,
        blobs: Arc<dyn BlobStore>,
        devices: Arc<dyn DeviceLookup>,
        gcode_analyzer: Arc<dyn GcodeAnalyzer>,
        config: PrintConfig,
    ) -> Result<Arc<Self>> {
        const PAGE: usize = 1000;
        let mut state = State::default();
        loop {
            let before = state.applied_seq;
            let rows = store
                .read_all(state.applied_seq, PAGE)
                .await
                .map_err(store_err)?;
            for row in &rows {
                state.apply(row);
            }
            if rows.is_empty() || state.applied_seq == before {
                break;
            }
        }
        let mgr = Arc::new_cyclic(|me| Self {
            me: me.clone(),
            store,
            blobs,
            devices,
            analyzer: gcode_analyzer,
            config,
            state: Mutex::new(state),
            cmd: tokio::sync::Mutex::new(()),
            runtime: Mutex::new(HashMap::new()),
            staged: Mutex::new(HashSet::new()),
            stage_after: Mutex::new(HashMap::new()),
            uploads: Mutex::new(HashMap::new()),
        });
        mgr.settle_interrupted().await?;
        Ok(mgr)
    }

    /// Drop schedules if automation was turned off. A request also cannot stay `Armed` across a restart:
    /// the process that was sending it is gone, and nobody
    /// knows whether the printer got the file. Fail it, so a person looks at the printer and files again.
    async fn settle_interrupted(&self) -> Result<()> {
        let _g = self.cmd.lock().await;
        if !self.config.queue_automation {
            let devices: Vec<_> = self.lock_state().scheduled.keys().cloned().collect();
            for device in devices {
                self.drop_schedule(
                    &device,
                    "scheduled starts are disabled in the server config",
                )
                .await?;
            }
        }
        let armed: Vec<PrintRequestId> = self
            .lock_state()
            .requests
            .values()
            .filter(|r| r.state == PrintRequestState::Armed)
            .map(|r| r.id.clone())
            .collect();
        for id in armed {
            tracing::warn!(request = %id, "request was armed when the server stopped; failing it");
            self.move_to(
                &id,
                PrintRequestState::Failed,
                Some(
                    "the server stopped while the job was being sent to the printer; check the \
                     printer, then file the request again"
                        .into(),
                ),
                Actor::System,
            )
            .await?;
        }
        Ok(())
    }

    pub(crate) fn lock_state(&self) -> MutexGuard<'_, State> {
        self.state.lock().unwrap_or_else(|e| e.into_inner())
    }

    pub(crate) fn lock_runtime(&self) -> MutexGuard<'_, HashMap<DeviceId, DeviceRuntime>> {
        self.runtime.lock().unwrap_or_else(|e| e.into_inner())
    }

    /// Append events to one stream, then apply the rows the store gives back. Callers hold `cmd`.
    pub(crate) async fn commit(&self, stream: StreamId, events: Vec<Event>) -> Result<()> {
        let rows = self
            .store
            .append(&stream, events)
            .await
            .map_err(store_err)?;
        let mut st = self.lock_state();
        for row in &rows {
            st.apply(row);
        }
        Ok(())
    }

    /// Check the move against `can_become`, then log it. Callers hold `cmd`.
    pub(crate) async fn move_to(
        &self,
        id: &PrintRequestId,
        to: PrintRequestState,
        reason: Option<String>,
        by: Actor,
    ) -> Result<()> {
        self.request_for_move(id, to)?;
        self.commit(
            StreamId::PrintRequest(id.clone()),
            vec![Event::PrintRequestMoved {
                request_id: id.clone(),
                to,
                reason,
                by,
            }],
        )
        .await
    }

    pub(crate) fn request_for_move(
        &self,
        id: &PrintRequestId,
        to: PrintRequestState,
    ) -> Result<PrintRequest> {
        let st = self.lock_state();
        let r = st
            .requests
            .get(id)
            .ok_or_else(|| PrintError::NotFound(format!("print request {id}")))?;
        if !r.state.can_become(to) {
            return refused(format!(
                "print request {id} is {:?} and cannot become {to:?}",
                r.state
            ));
        }
        Ok(r.clone())
    }

    /// Fetch a blob and check it is byte for byte what its reference says.
    pub(crate) async fn fetch_verified(&self, blob: &BlobRef) -> Result<Bytes> {
        let data = self.blobs.get(&blob.sha256).await.map_err(store_err)?;
        if !sha256_hex(&data).eq_ignore_ascii_case(&blob.sha256) {
            return refused(format!(
                "the stored file {} does not match its SHA-256; it was changed or damaged",
                blob.sha256
            ));
        }
        if data.len() as u64 != blob.size {
            return refused(format!(
                "the stored file {} is {} bytes, not the {} it was filed with",
                blob.sha256,
                data.len(),
                blob.size
            ));
        }
        Ok(data)
    }

    // ---- reads ------------------------------------------------------------------------------------------------

    /// Every request ever filed, newest first.
    pub fn list_requests(&self) -> Vec<PrintRequest> {
        let mut all: Vec<PrintRequest> = self.lock_state().requests.values().cloned().collect();
        all.sort_by(|a, b| (b.created, &b.id).cmp(&(a.created, &a.id)));
        all
    }

    /// Requests waiting to print.
    pub fn waiting_count(&self) -> u32 {
        let st = self.lock_state();
        st.requests
            .values()
            .filter(|r| r.state == PrintRequestState::Queued)
            .count() as u32
    }

    /// State plus the current and next request for one printer.
    pub async fn device_availability(&self, device_id: &DeviceId) -> Result<DeviceAvailability> {
        self.device_availability_at(device_id, Ts::now()).await
    }

    pub async fn device_availability_at(
        &self,
        device_id: &DeviceId,
        now: Ts,
    ) -> Result<DeviceAvailability> {
        let device = self
            .devices
            .get(device_id)
            .ok_or_else(|| PrintError::NotFound(format!("device {device_id}")))?;
        let status = device.status().await.map_err(device_err)?;
        let attention = self.offline_note(device_id, now);
        let st = self.lock_state();
        let current = st.active_on(device_id).cloned();
        let queued = st.queued_on(device_id);
        Ok(DeviceAvailability {
            device_id: device_id.clone(),
            state: status.state,
            available: status.accepts_job() && current.is_none(),
            next: queued.first().map(|r| (*r).clone()),
            queued: queued.len() as u32,
            current,
            loaded_spool: st.spool_in(device_id).cloned(),
            attention,
        })
    }

    /// The printer's status is `Offline` during a run for longer than the grace period.
    pub(crate) fn offline_note(&self, device_id: &DeviceId, now: Ts) -> Option<String> {
        let title = self.lock_state().running_on(device_id)?.title.clone();
        let since = self.lock_runtime().get(device_id)?.offline_since?;
        let elapsed = now.0.saturating_sub(since.0).max(0) as u128;
        (elapsed >= self.config.offline_grace.as_millis()).then(|| {
            format!(
                "the printer has been unreachable for {} min during \"{title}\"; the job is still \
                 shown as running, check the printer",
                elapsed / 60_000
            )
        })
    }

    // ---- starting ---------------------------------------------------------------------------------------------

    /// The request a start would take on this printer (`want`, or else the first in the queue), after the
    /// one-job-at-a-time and filament checks.
    fn pick(&self, device_id: &DeviceId, want: Option<&PrintRequestId>) -> Result<PrintRequest> {
        let st = self.lock_state();
        if let Some(active) = st.active_on(device_id) {
            return refused(format!(
                "print request {} is already {:?} on this printer; one job at a time",
                active.id, active.state
            ));
        }
        let next = match want {
            None => match st.queued_on(device_id).first() {
                Some(r) => (*r).clone(),
                None => {
                    return Err(PrintError::NotFound(format!(
                        "no print request waiting for device {device_id}"
                    )));
                }
            },
            Some(id) => {
                let r = st
                    .requests
                    .get(id)
                    .ok_or_else(|| PrintError::NotFound(format!("print request {id}")))?;
                if r.state != PrintRequestState::Queued {
                    return refused(format!(
                        "print request {id} is {:?}, not waiting in the queue",
                        r.state
                    ));
                }
                r.clone()
            }
        };
        check_filament(&st, &next)?;
        Ok(next)
    }

    /// A job observed between watcher ticks also invalidates the previous clear-bed confirmation.
    async fn check_ready(&self, device: &dyn PrinterDevice) -> Result<()> {
        let status = device.status().await.map_err(device_err)?;
        if status.accepts_job() {
            return Ok(());
        }
        let state = status.state;
        if has_job(state) {
            self.observe_status(status, Ts::now()).await?;
        }
        refused(format!(
            "the printer is {state:?} and cannot take a job now"
        ))
    }

    /// Send one queued request to its printer and start it.
    ///
    /// This runs in its own task. Callers are often HTTP requests, which are dropped when the client goes away
    /// (a card that is redrawn or closed). Dropping a start halfway would leave the request `Armed` for good.
    async fn start(
        &self,
        device_id: &DeviceId,
        want: Option<&PrintRequestId>,
        bed_clear: bool,
        filament_loaded: bool,
        level_bed: bool,
        expected_schedule: Option<&ScheduledStart>,
    ) -> Result<PrintRequest> {
        let me = self
            .me
            .upgrade()
            .ok_or_else(|| PrintError::Other("the server is shutting down".into()))?;
        let device_id = device_id.clone();
        let want = want.cloned();
        let schedule = expected_schedule.cloned();
        tokio::spawn(async move {
            let started = me
                .run_start(
                    &device_id,
                    want.as_ref(),
                    bed_clear,
                    filament_loaded,
                    level_bed,
                    schedule.as_ref(),
                )
                .await;
            // Logged here: the caller may be gone. `start_due` logs its own.
            if schedule.is_none()
                && let Err(e) = &started
            {
                tracing::warn!(device = %device_id, "a print did not start: {e}");
            }
            started
        })
        .await
        .map_err(|e| PrintError::Other(format!("starting the print did not finish: {e}")))?
    }

    async fn run_start(
        &self,
        device_id: &DeviceId,
        want: Option<&PrintRequestId>,
        bed_clear: bool,
        filament_loaded: bool,
        level_bed: bool,
        expected_schedule: Option<&ScheduledStart>,
    ) -> Result<PrintRequest> {
        confirmed(bed_clear, filament_loaded)?;
        let device = self
            .devices
            .get(device_id)
            .ok_or_else(|| PrintError::NotFound(format!("device {device_id}")))?;
        let uses = self.bed_uses(device_id);
        self.check_ready(device.as_ref()).await?;

        let candidate = self.pick(device_id, want)?;
        // What prints is exactly what was filed: read the file again and compare its hash.
        let data = self.fetch_verified(&candidate.gcode).await?;

        let (request, turn) = {
            let _g = self.cmd.lock().await;
            if let Some(sched) = expected_schedule
                && self.lock_state().scheduled.get(device_id) != Some(sched)
            {
                return refused(
                    "the scheduled start was changed or called off before it could begin",
                );
            }
            // Nothing may have changed while the file was read.
            if self.bed_uses(device_id) != uses {
                return refused(
                    "the printer was used while preparing the print; check the bed again",
                );
            }
            let again = self.pick(device_id, want)?;
            if again.id != candidate.id || again.gcode != candidate.gcode {
                return refused("the queue changed while the print was being prepared; try again");
            }
            self.move_to(&again.id, PrintRequestState::Armed, None, Actor::Person)
                .await?;
            // A start scheduled for another print counted on this clear bed.
            self.drop_schedule(device_id, "another print was started on the printer")
                .await?;
            self.use_bed(device_id);
            (again, self.bed_uses(device_id))
        };
        let id = request.id.clone();
        // While this one sends, the request may go back to the queue and be confirmed a second time. Each start acts
        // only on its own confirmation.
        let still_ours = || {
            self.bed_uses(device_id) == turn
                && self
                    .lock_state()
                    .active_on(device_id)
                    .is_some_and(|r| r.id == id && r.state == PrintRequestState::Armed)
        };

        let file_name = request.printer_file();
        let uploading = self.upload_lock(device_id);
        let sent = tokio::time::timeout(self.config.send_timeout, async {
            let _u = uploading.lock().await;
            device.upload(&file_name, data).await
        })
        .await;
        let problem = match sent {
            Ok(Ok(())) => None,
            Ok(Err(e)) => Some(e.to_string()),
            Err(_) => Some(format!("not done within {:?}", self.config.send_timeout)),
        };
        if let Some(e) = problem {
            let msg = format!("sending the file to the printer failed: {e}");
            let _g = self.cmd.lock().await;
            if still_ours() {
                self.back_to_queue(&id, &msg).await?;
            }
            return Err(PrintError::Other(msg));
        }
        self.lock_staged().insert(id.clone());

        // Uploads can take minutes. The printer may have taken another job in the meantime.
        let ready = self.check_ready(device.as_ref()).await;
        let _g = self.cmd.lock().await;
        let current = self.get(&id).await?.state;
        if !still_ours() {
            return refused(format!(
                "print request {id} became {current:?} while it was being sent; nothing was started"
            ));
        }
        if let Err(e) = ready {
            let msg = format!("the printer could not take the job: {e}");
            self.back_to_queue(&id, &msg).await?;
            return Err(PrintError::Other(msg));
        }
        let options = StartOptions {
            level_bed,
            time_lapse: request.time_lapse,
        };
        if let Err(e) = device.start(&file_name, options).await {
            let said_no = matches!(e, DeviceError::Refused(_));
            let msg = format!("the printer did not start the job: {}", device_err(e));
            if said_no {
                self.back_to_queue(&id, &msg).await?;
                return Err(PrintError::Other(msg));
            }
            // Without an answer the job may be running, so do not offer to start it a second time.
            self.move_to(
                &id,
                PrintRequestState::Failed,
                Some(msg.clone()),
                Actor::System,
            )
            .await?;
            return Err(PrintError::Other(msg));
        }
        self.move_to(&id, PrintRequestState::Running, None, Actor::System)
            .await?;
        self.reset_run(device_id);
        self.get(&id).await
    }

    // ---- the queue: scheduled starts and files on the printers ------------------------------------------------

    /// Drop a printer's scheduled start, if it has one. Callers hold `cmd`.
    pub(crate) async fn drop_schedule(
        &self,
        device_id: &DeviceId,
        reason: &str,
    ) -> Result<Option<ScheduledStart>> {
        let Some(old) = self.lock_state().scheduled.get(device_id).cloned() else {
            return Ok(None);
        };
        tracing::info!(request = %old.request_id, "scheduled start dropped: {reason}");
        self.commit(
            StreamId::Device(device_id.clone()),
            vec![Event::PrintStartUnscheduled {
                device_id: device_id.clone(),
                request_id: old.request_id.clone(),
                reason: reason.into(),
            }],
        )
        .await?;
        if let Some(rt) = self.lock_runtime().get_mut(device_id) {
            rt.start_blocked = None;
        }
        Ok(Some(old))
    }

    /// Start what is due. A printer that is not ready is tried again until the schedule window closes.
    pub async fn start_due(&self, now: Ts) {
        if !self.config.queue_automation {
            return;
        }
        let due: Vec<ScheduledStart> = self
            .lock_state()
            .scheduled
            .values()
            .filter(|s| s.at.0 <= now.0)
            .cloned()
            .collect();
        for s in due {
            let late = now.0.saturating_sub(s.at.0) as i128;
            if late > self.config.schedule_window.as_millis() as i128 {
                let _g = self.cmd.lock().await;
                if self.lock_state().scheduled.get(&s.device_id) != Some(&s) {
                    continue;
                }
                let blocked = self
                    .lock_runtime()
                    .get_mut(&s.device_id)
                    .and_then(|r| r.start_blocked.take())
                    .unwrap_or_else(|| "the server was not running then".into());
                let why = format!("it could not start near its time: {blocked}");
                if let Err(e) = self.drop_schedule(&s.device_id, &why).await {
                    tracing::warn!(request = %s.request_id, "dropping a scheduled start failed: {e}");
                }
                continue;
            }
            match self
                .start(
                    &s.device_id,
                    Some(&s.request_id),
                    true,
                    true,
                    s.level_bed,
                    Some(&s),
                )
                .await
            {
                Ok(r) => {
                    if let Some(rt) = self.lock_runtime().get_mut(&s.device_id) {
                        rt.start_blocked = None;
                    }
                    tracing::info!(request = %r.id, "scheduled print started");
                }
                Err(e) => {
                    tracing::warn!(request = %s.request_id, "scheduled start did not happen yet: {e}");
                    if self.lock_state().scheduled.get(&s.device_id) == Some(&s) {
                        self.lock_runtime()
                            .entry(s.device_id.clone())
                            .or_default()
                            .start_blocked = Some(e.to_string());
                    }
                }
            }
        }
    }

    /// Put the files of queued requests on their printers while those are free, so a person can start one on the
    /// printer's screen.
    pub async fn stage_queue(&self) {
        if !self.config.queue_automation {
            return;
        }
        for device in self.devices.list() {
            let device_id = device.info().id.clone();
            let missing: Vec<PrintRequest> = {
                let st = self.lock_state();
                if st.active_on(&device_id).is_some() {
                    continue;
                }
                let staged = self.lock_staged();
                let after = self.stage_after.lock().unwrap_or_else(|e| e.into_inner());
                let now = std::time::Instant::now();
                st.queued_on(&device_id)
                    .into_iter()
                    .filter(|r| !staged.contains(&r.id))
                    .filter(|r| after.get(&r.id).is_none_or(|t| *t <= now))
                    .cloned()
                    .collect()
            };
            for r in missing {
                let uploading = self.upload_lock(&device_id);
                let _u = uploading.lock().await;
                if self.lock_state().active_on(&device_id).is_some()
                    || self.check_ready(device.as_ref()).await.is_err()
                {
                    break;
                }
                let sent = async {
                    let data = self.fetch_verified(&r.gcode).await?;
                    // The snapshot predates the previous uploads and the file read.
                    {
                        let st = self.lock_state();
                        if st.active_on(&device_id).is_some()
                            || !st.order.contains(&r.id)
                            || self.lock_staged().contains(&r.id)
                        {
                            return Ok(());
                        }
                    }
                    device
                        .upload(&r.printer_file(), data)
                        .await
                        .map_err(device_err)?;
                    self.lock_staged().insert(r.id.clone());
                    Ok::<_, PrintError>(())
                }
                .await;
                if let Err(e) = sent {
                    tracing::warn!(request = %r.id, "putting the queued file on the printer failed: {e}");
                    self.stage_after
                        .lock()
                        .unwrap_or_else(|e| e.into_inner())
                        .insert(r.id, std::time::Instant::now() + self.config.stage_retry);
                }
            }
        }
    }

    fn lock_staged(&self) -> MutexGuard<'_, HashSet<PrintRequestId>> {
        self.staged.lock().unwrap_or_else(|e| e.into_inner())
    }

    fn upload_lock(&self, device_id: &DeviceId) -> Arc<tokio::sync::Mutex<()>> {
        self.uploads
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .entry(device_id.clone())
            .or_default()
            .clone()
    }

    pub(crate) fn use_bed(&self, device_id: &DeviceId) {
        self.lock_runtime()
            .entry(device_id.clone())
            .or_default()
            .bed_uses += 1;
    }

    /// A confirmed start that started nothing: the request waits for a person again, first in the queue, with
    /// `why`. The confirmation is used up. Callers hold `cmd`.
    pub(crate) async fn back_to_queue(&self, id: &PrintRequestId, why: &str) -> Result<()> {
        self.stage_after
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .insert(
                id.clone(),
                std::time::Instant::now() + self.config.stage_retry,
            );
        self.move_to(
            id,
            PrintRequestState::Queued,
            Some(why.to_owned()),
            Actor::System,
        )
        .await
    }

    pub(crate) fn reset_run(&self, device_id: &DeviceId) {
        let mut rt = self.lock_runtime();
        let r = rt.entry(device_id.clone()).or_default();
        r.last_progress = None;
        r.reach = PrintReach::default();
        r.saw_active = false;
    }
}

#[async_trait]
impl PrintService for PrintManager {
    async fn file_request(&self, new: NewPrintRequest) -> Result<PrintRequest> {
        if new.title.trim().is_empty() {
            return refused("a print request needs a title");
        }
        let device = self
            .devices
            .get(&new.device_id)
            .ok_or_else(|| PrintError::NotFound(format!("device {}", new.device_id)))?;
        let profile = device.profile().clone();
        if !profile.materials.is_empty()
            && !profile
                .materials
                .iter()
                .any(|m| m.eq_ignore_ascii_case(&new.material))
        {
            return refused(format!(
                "this printer does not take {}; it takes {}",
                new.material,
                profile.materials.join(", ")
            ));
        }
        if !new.preset_family.is_empty() && new.preset_family != profile.preset_family {
            return refused(format!(
                "the file was sliced with the {} presets but this printer uses {}",
                new.preset_family, profile.preset_family
            ));
        }
        if new.time_lapse && !profile.time_lapse {
            return refused(
                "the server cannot get time-lapses from this printer; file it without `time_lapse`",
            );
        }
        if let Some(model) = &new.model
            && !self.blobs.exists(&model.sha256).await.map_err(store_err)?
        {
            return Err(PrintError::NotFound(format!("model file {}", model.sha256)));
        }

        // The file itself, never the agent's description of it.
        let data = self.blobs.get(&new.gcode.sha256).await.map_err(store_err)?;
        let sha256 = sha256_hex(&data);
        if !sha256.eq_ignore_ascii_case(&new.gcode.sha256) {
            return refused(format!(
                "the stored file {} does not match its SHA-256",
                new.gcode.sha256
            ));
        }
        let gcode = BlobRef {
            sha256,
            size: data.len() as u64,
            name: new.gcode.name.clone(),
            media_type: new
                .gcode
                .media_type
                .clone()
                .or_else(|| Some("text/x.gcode".into())),
        };
        let analyzer = self.analyzer.clone();
        let material = new.material.clone();
        let profile_for_analysis = profile.clone();
        let report = tokio::task::spawn_blocking(move || {
            let text = std::str::from_utf8(&data).map_err(|_| "the G-code is not valid text")?;
            Ok::<_, &'static str>(analyzer.analyze(text, &profile_for_analysis, &material))
        })
        .await
        .map_err(|e| PrintError::Other(format!("G-code analysis did not finish: {e}")))?
        .map_err(|e| PrintError::Refused(e.into()))?;

        let failed: Vec<String> = report
            .checks
            .iter()
            .filter(|c| !c.ok)
            .map(|c| format!("{}: {}", c.name, c.detail))
            .collect();
        if !failed.is_empty() {
            return refused(format!(
                "the G-code failed {} check(s): {}",
                failed.len(),
                failed.join("; ")
            ));
        }
        if report.layers == 0 || !report.filament_g.is_finite() || report.filament_g <= 0.0 {
            return refused("the G-code prints nothing: no layers or no filament used");
        }

        let summary = PrintSummary {
            weight_g: report.filament_g,
            time_s: report.time_s,
            layers: report.layers,
            material: new.material.clone(),
            nozzle_c: report.max_nozzle_c,
            bed_c: report.max_bed_c,
            preset_family: profile.preset_family.clone(),
            settings: new.settings.clone(),
            size_mm: {
                let [x0, y0, z0, x1, y1, z1] = report.bounds_mm;
                let size = [x1 - x0, y1 - y0, z1 - z0];
                size.iter()
                    .all(|v| v.is_finite() && *v >= 0.0)
                    .then_some(size)
            },
        };

        let _g = self.cmd.lock().await;
        if let Some(spool_id) = &new.spool_id {
            let st = self.lock_state();
            let spool = st
                .spools
                .get(spool_id)
                .ok_or_else(|| PrintError::NotFound(format!("spool {spool_id}")))?;
            if !spool.material.eq_ignore_ascii_case(&new.material) {
                return refused(format!(
                    "spool {spool_id} is {} but the print is {}",
                    spool.material, new.material
                ));
            }
            check_balance(spool, summary.weight_g)?;
        }

        let now = Ts::now();
        // Under the command lock, so two requests cannot take the same name.
        let file_name = self
            .lock_state()
            .free_file_name(&new.device_id, &new.file_name);
        let request = PrintRequest {
            id: PrintRequestId::new(),
            device_id: new.device_id,
            title: new.title,
            file_name: Some(file_name),
            note: new.note,
            model: new.model,
            gcode,
            summary,
            spool_id: new.spool_id,
            time_lapse: new.time_lapse,
            state: PrintRequestState::Drafted,
            created: now,
            updated: now,
            reason: None,
        };
        debug_assert!(request.state.can_become(PrintRequestState::Queued));
        // Filing is the agent's door (`file_request` is agent-callable only), so the log records an agent.
        let by = Actor::Agent;
        let id = request.id.clone();
        self.commit(
            StreamId::PrintRequest(id.clone()),
            vec![
                Event::PrintRequestFiled { request },
                Event::PrintRequestMoved {
                    request_id: id.clone(),
                    to: PrintRequestState::Queued,
                    reason: None,
                    by,
                },
            ],
        )
        .await?;
        self.get(&id).await
    }

    async fn get(&self, id: &PrintRequestId) -> Result<PrintRequest> {
        self.lock_state()
            .requests
            .get(id)
            .cloned()
            .ok_or_else(|| PrintError::NotFound(format!("print request {id}")))
    }

    async fn queue(&self) -> Result<QueueView> {
        let st = self.lock_state();
        let queue = st
            .order
            .iter()
            .filter_map(|i| st.requests.get(i).cloned())
            .collect();
        let staged = self.lock_staged();
        let on_printer = st
            .order
            .iter()
            .filter(|i| staged.contains(i))
            .cloned()
            .collect();
        let active = st
            .requests
            .values()
            .filter(|r| {
                matches!(
                    r.state,
                    PrintRequestState::Armed | PrintRequestState::Running
                )
            })
            .cloned()
            .collect();
        Ok(QueueView {
            queue,
            active,
            scheduled: st.scheduled.values().cloned().collect(),
            on_printer,
        })
    }

    async fn request_of_file(
        &self,
        device_id: &DeviceId,
        file: &str,
    ) -> Result<Option<PrintRequest>> {
        Ok(self.lock_state().request_of_file(device_id, file).cloned())
    }

    async fn cancel(&self, id: &PrintRequestId, by: Actor) -> Result<PrintRequest> {
        let _g = self.cmd.lock().await;
        let r = self.request_for_move(id, PrintRequestState::Cancelled)?;
        if by == Actor::Agent && r.state != PrintRequestState::Queued {
            // Nothing armed or running is an agent's to cancel.
            return refused(format!(
                "an agent can only cancel a request that waits in the queue; {id} is {:?}",
                r.state
            ));
        }
        if r.state == PrintRequestState::Running {
            let mut reason = "stopped while running".to_string();
            match self.devices.get(&r.device_id) {
                Some(device) => {
                    // Before the stop, which may reset what the printer counts.
                    if let Ok(status) = device.status().await {
                        self.note_reach(&r, &status);
                    }
                    if let Err(e) = device.stop().await {
                        tracing::warn!(request = %id, "printer did not confirm stop: {e}");
                        reason = format!(
                            "cancelled on the server, but the printer did not confirm the stop \
                             ({e}); check the printer"
                        );
                    }
                }
                None => {
                    reason = "cancelled on the server, but the printer is no longer registered; check the printer"
                        .into();
                }
            }
            self.end_run(&r, PrintRequestState::Cancelled, Some(reason), by)
                .await?;
        } else {
            self.move_to(id, PrintRequestState::Cancelled, None, by)
                .await?;
        }
        self.get(id).await
    }

    async fn reorder(&self, order: Vec<PrintRequestId>) -> Result<()> {
        let _g = self.cmd.lock().await;
        let previous = {
            let st = self.lock_state();
            let mut want: Vec<&PrintRequestId> = st.order.iter().collect();
            let mut got: Vec<&PrintRequestId> = order.iter().collect();
            want.sort();
            got.sort();
            if want != got {
                return refused(
                    "the new order must list every queued request exactly once, and nothing else",
                );
            }
            st.order.clone()
        };
        if previous == order {
            return Ok(());
        }
        self.commit(
            StreamId::Server,
            vec![Event::PrintQueueReordered { order, previous }],
        )
        .await
    }

    async fn remove_from_queue(&self, id: &PrintRequestId, by: Actor) -> Result<PrintRequest> {
        let _g = self.cmd.lock().await;
        let r = self.get(id).await?;
        if r.state != PrintRequestState::Queued {
            return refused(format!(
                "print request {id} is {:?}, not waiting in the queue",
                r.state
            ));
        }
        self.move_to(id, PrintRequestState::Cancelled, None, by)
            .await?;
        if let Some(rt) = self.lock_runtime().get_mut(&r.device_id) {
            rt.start_blocked = None;
        }
        self.get(id).await
    }

    async fn start_next(
        &self,
        device_id: &DeviceId,
        bed_clear: bool,
        filament_loaded: bool,
        level_bed: bool,
    ) -> Result<PrintRequest> {
        self.start(device_id, None, bed_clear, filament_loaded, level_bed, None)
            .await
    }

    async fn start_request(
        &self,
        id: &PrintRequestId,
        bed_clear: bool,
        filament_loaded: bool,
        level_bed: bool,
    ) -> Result<PrintRequest> {
        let device_id = self.get(id).await?.device_id;
        self.start(
            &device_id,
            Some(id),
            bed_clear,
            filament_loaded,
            level_bed,
            None,
        )
        .await
    }

    async fn schedule_start(
        &self,
        id: &PrintRequestId,
        at: Ts,
        bed_clear: bool,
        filament_loaded: bool,
        level_bed: bool,
    ) -> Result<ScheduledStart> {
        confirmed(bed_clear, filament_loaded)?;
        if !self.config.queue_automation {
            return refused("scheduled starts are disabled in the server config");
        }
        validate_schedule_time(at, Ts::now())?;
        let device_id = self.get(id).await?.device_id;
        let device = self
            .devices
            .get(&device_id)
            .ok_or_else(|| PrintError::NotFound(format!("device {device_id}")))?;
        // An unreachable printer is fine (it may be switched off until then); one with a job on it is not.
        let uses = self.bed_uses(&device_id);
        if let Ok(status) = device.status().await
            && has_job(status.state)
        {
            self.observe_status(status, Ts::now()).await?;
            return refused("a print is on the printer, so the bed is not clear");
        }

        let _g = self.cmd.lock().await;
        validate_schedule_time(at, Ts::now())?;
        let request = self.get(id).await?;
        if self.bed_uses(&device_id) != uses || self.lock_state().active_on(&device_id).is_some() {
            return refused(
                "a print is on the printer, so the bed is not clear; say it again when that print is off",
            );
        }
        if request.state != PrintRequestState::Queued {
            return refused(format!(
                "print request {id} is {:?}, not waiting in the queue",
                request.state
            ));
        }
        check_filament(&self.lock_state(), &request)?;
        let start = ScheduledStart {
            device_id: device_id.clone(),
            request_id: id.clone(),
            at,
            level_bed,
        };
        self.commit(
            StreamId::Device(device_id.clone()),
            vec![Event::PrintStartScheduled {
                start: start.clone(),
            }],
        )
        .await?;
        if let Some(rt) = self.lock_runtime().get_mut(&device_id) {
            rt.start_blocked = None;
        }
        Ok(start)
    }

    async fn unschedule_start(
        &self,
        device_id: &DeviceId,
        reason: &str,
    ) -> Result<Option<ScheduledStart>> {
        let _g = self.cmd.lock().await;
        self.drop_schedule(device_id, reason).await
    }

    fn bed_uses(&self, device_id: &DeviceId) -> u64 {
        self.lock_runtime().get(device_id).map_or(0, |r| r.bed_uses)
    }

    async fn spools(&self) -> Result<Vec<Spool>> {
        Ok(self.lock_state().spools.values().cloned().collect())
    }

    async fn add_spool(&self, new: AddSpool) -> Result<Spool> {
        if new.material.trim().is_empty() {
            return refused("a spool needs a material");
        }
        if !new.initial_g.is_finite() || new.initial_g <= 0.0 {
            return refused("a spool needs a starting weight above 0 g");
        }
        let diameter_mm = new.diameter_mm.unwrap_or(1.75);
        if !diameter_mm.is_finite() || diameter_mm <= 0.0 {
            return refused("the filament diameter must be above 0 mm");
        }
        let spool = Spool {
            id: SpoolId::new(),
            material: new.material.trim().to_string(),
            color: new.color,
            brand: new.brand,
            diameter_mm,
            initial_g: new.initial_g,
            remaining_g: new.initial_g,
            loaded_in: None,
        };
        let _g = self.cmd.lock().await;
        self.commit(
            StreamId::Spool(spool.id.clone()),
            vec![Event::SpoolAdded {
                spool: spool.clone(),
            }],
        )
        .await?;
        Ok(spool)
    }

    async fn load_spool(&self, spool_id: &SpoolId, device_id: Option<DeviceId>) -> Result<()> {
        let _g = self.cmd.lock().await;
        let mut events: Vec<(SpoolId, Event)> = Vec::new();
        {
            let st = self.lock_state();
            let spool = st
                .spools
                .get(spool_id)
                .ok_or_else(|| PrintError::NotFound(format!("spool {spool_id}")))?;
            if let Some(d) = &device_id
                && self.devices.get(d).is_none()
            {
                return Err(PrintError::NotFound(format!("device {d}")));
            }
            if spool.loaded_in == device_id {
                return Ok(());
            }
            // Swapping filament under a running job would charge the wrong spool.
            let mut touched: Vec<&DeviceId> = Vec::new();
            touched.extend(spool.loaded_in.as_ref());
            touched.extend(device_id.as_ref());
            for d in touched {
                if let Some(active) = st.active_on(d) {
                    return refused(format!(
                        "print request {} is {:?} on that printer; change the spool after it ends",
                        active.id, active.state
                    ));
                }
            }
            if let Some(d) = &device_id
                && let Some(other) = st.spool_in(d)
            {
                events.push((
                    other.id.clone(),
                    Event::SpoolLoaded {
                        spool_id: other.id.clone(),
                        device_id: None,
                    },
                ));
            }
            events.push((
                spool_id.clone(),
                Event::SpoolLoaded {
                    spool_id: spool_id.clone(),
                    device_id,
                },
            ));
        }
        for (id, event) in events {
            self.commit(StreamId::Spool(id), vec![event]).await?;
        }
        Ok(())
    }

    async fn set_spool_weight(
        &self,
        spool_id: &SpoolId,
        remaining_g: f32,
        note: Option<String>,
        by: Actor,
    ) -> Result<Spool> {
        let _g = self.cmd.lock().await;
        let previous_g = {
            let st = self.lock_state();
            let spool = st
                .spools
                .get(spool_id)
                .ok_or_else(|| PrintError::NotFound(format!("spool {spool_id}")))?;
            if !(0.0..=spool.initial_g).contains(&remaining_g) {
                return refused(format!(
                    "{remaining_g} g cannot be left on a spool that had {} g when new; give the filament alone, \
                     without the weight of the empty spool",
                    spool.initial_g
                ));
            }
            // The whole print is deducted when it ends, also the part that was already off the scale.
            if let Some(d) = &spool.loaded_in
                && let Some(active) = st.active_on(d)
            {
                return refused(format!(
                    "print request {} is {:?} with this spool; set its weight after the print ends",
                    active.id, active.state
                ));
            }
            spool.remaining_g
        };
        self.commit(
            StreamId::Spool(spool_id.clone()),
            vec![Event::SpoolWeighed {
                spool_id: spool_id.clone(),
                remaining_g,
                previous_g,
                note: note.map(|n| n.trim().to_string()).filter(|n| !n.is_empty()),
                by,
            }],
        )
        .await?;
        self.lock_state()
            .spools
            .get(spool_id)
            .cloned()
            .ok_or_else(|| PrintError::NotFound(format!("spool {spool_id}")))
    }

    async fn spool_history(&self, spool_id: &SpoolId) -> Result<SpoolHistory> {
        self.history_of(spool_id).await
    }

    async fn remove_spool(&self, spool_id: &SpoolId) -> Result<()> {
        let _g = self.cmd.lock().await;
        {
            let st = self.lock_state();
            let spool = st
                .spools
                .get(spool_id)
                .ok_or_else(|| PrintError::NotFound(format!("spool {spool_id}")))?;
            if let Some(d) = &spool.loaded_in
                && let Some(active) = st.active_on(d)
            {
                return refused(format!(
                    "print request {} is {:?} with this spool; remove it after the print ends",
                    active.id, active.state
                ));
            }
        }
        self.commit(
            StreamId::Spool(spool_id.clone()),
            vec![Event::SpoolRemoved {
                spool_id: spool_id.clone(),
            }],
        )
        .await
    }
}
