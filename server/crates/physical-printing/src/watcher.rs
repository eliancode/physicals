//! Watching printers: logs state changes, and settles a running request from what its printer reports.
//!
//! The rules for a `Running` request, from the printer's [`PrinterState`]:
//! - `Finished` -> `Done` and deduct the reviewed weight, or `Cancelled` without a deduction for a reported stop.
//! - `Error` -> `Failed`, with the printer's message.
//! - `Idle` without a `Finished` first -> `Done` only if the last progress seen was about 100%, else `Failed`.
//! - `Offline` -> nothing. The request stays `Running`; after [`crate::PrintConfig::offline_grace`] the printer is flagged
//!   in its availability. A blip must not fail a print that is still going.
//!
//! A printer that starts a job the server did not send is looked at too: if the file is a queued request's, a person
//! started it on the printer and that request is now `Running`. Anything else only means the bed is in use, so a
//! scheduled start is dropped.
//!
//! `Idle` and `Finished` are ignored for a moment after a job starts (see [`crate::PrintConfig::start_grace`]) because
//! the printer may still be reporting the previous state.

use crate::manager::{PrintManager, device_err, has_job};
use crate::{PrintError, Result};
use physical_device::PrinterDevice;
use physical_types::device::{DeviceStatus, PrinterState};
use physical_types::event::{Actor, Event};
use physical_types::printing::{PrintRequest, PrintRequestState};
use physical_types::*;
use std::collections::HashSet;
use std::sync::Arc;
use tokio::sync::broadcast::error::RecvError;
use tokio::task::{JoinHandle, JoinSet};

/// The background tasks started by [`PrintManager::spawn_watchers`]. Dropping it stops them.
pub struct Watchers {
    supervisor: JoinHandle<()>,
    queue: JoinHandle<()>,
}

impl Watchers {
    pub fn shutdown(self) {}
}

impl Drop for Watchers {
    fn drop(&mut self) {
        self.supervisor.abort();
        self.queue.abort();
    }
}

impl PrintManager {
    /// Watch every registered printer (and any that is registered later).
    pub fn spawn_watchers(self: &Arc<Self>) -> Watchers {
        let me = self.clone();
        let supervisor = tokio::spawn(async move {
            let mut children: JoinSet<DeviceId> = JoinSet::new();
            let mut watched: HashSet<DeviceId> = HashSet::new();
            let mut rescan = tokio::time::interval(me.config.rescan_interval);
            loop {
                tokio::select! {
                    _ = rescan.tick() => {
                        for device in me.devices.list() {
                            let id = device.info().id.clone();
                            if watched.insert(id) {
                                children.spawn(me.clone().watch_device(device));
                            }
                        }
                    }
                    Some(done) = children.join_next(), if !children.is_empty() => {
                        if let Ok(id) = done {
                            watched.remove(&id);
                        }
                    }
                }
            }
        });
        // Its own task: sending a file to a printer takes a while and must not hold up the watching.
        let me = self.clone();
        let queue = tokio::spawn(async move {
            let mut tick = tokio::time::interval(me.config.queue_interval);
            loop {
                tick.tick().await;
                me.start_due(Ts::now()).await;
                me.stage_queue().await;
            }
        });
        Watchers { supervisor, queue }
    }

    /// One printer: listen to its live updates and poll it, until it is unregistered.
    async fn watch_device(self: Arc<Self>, device: Arc<dyn PrinterDevice>) -> DeviceId {
        let id = device.info().id.clone();
        let mut rx = device.subscribe();
        let mut poll = tokio::time::interval(self.config.poll_interval);
        loop {
            tokio::select! {
                msg = rx.recv() => match msg {
                    Ok(status) => self.observe_logged(status).await,
                    Err(RecvError::Lagged(_)) => self.poll_device(&device).await,
                    Err(RecvError::Closed) => {
                        // The driver dropped its feed; keep polling until the printer is unregistered.
                        tokio::time::sleep(self.config.poll_interval).await;
                        rx = device.subscribe();
                    }
                },
                _ = poll.tick() => {
                    if self.devices.get(&id).is_none() {
                        return id;
                    }
                    self.poll_device(&device).await;
                    self.check_offline(Ts::now());
                }
            }
        }
    }

    async fn poll_device(&self, device: &Arc<dyn PrinterDevice>) {
        let status = match device.status().await {
            Ok(s) => s,
            Err(e) => {
                let mut s = DeviceStatus::offline(device.info().id.clone());
                s.message = Some(e.to_string());
                s
            }
        };
        self.observe_logged(status).await;
    }

    async fn observe_logged(&self, status: DeviceStatus) {
        let device_id = status.device_id.clone();
        if let Err(e) = self.observe_status(status, Ts::now()).await {
            tracing::warn!(device = %device_id, "handling printer status failed: {e}");
        }
    }

    /// Warn once when a printer has been offline during a run for longer than the grace period.
    pub fn check_offline(&self, now: Ts) {
        let devices: Vec<DeviceId> = self.lock_runtime().keys().cloned().collect();
        for id in devices {
            let Some(note) = self.offline_note(&id, now) else {
                continue;
            };
            let mut rt = self.lock_runtime();
            if let Some(r) = rt.get_mut(&id)
                && !r.offline_warned
            {
                r.offline_warned = true;
                tracing::warn!(device = %id, "{note}");
            }
        }
    }

    /// Take one status report for a printer: log a change of state (never a progress tick), then settle the
    /// request running on it, if any. `now` is passed in so the timing rules are testable.
    pub async fn observe_status(&self, status: DeviceStatus, now: Ts) -> Result<()> {
        let _g = self.cmd.lock().await;
        let device_id = status.device_id.clone();

        let changed = self.lock_state().device_states.get(&device_id) != Some(&status.state);
        if changed {
            self.commit(
                StreamId::Device(device_id.clone()),
                vec![Event::DeviceStateChanged {
                    status: status.clone(),
                }],
            )
            .await?;
        }

        if has_job(status.state) {
            self.job_seen(&status).await?;
        }

        let saw_active = {
            let mut rt = self.lock_runtime();
            let r = rt.entry(device_id.clone()).or_default();
            if status.state == PrinterState::Offline {
                r.offline_since.get_or_insert(now);
            } else {
                r.offline_since = None;
                r.offline_warned = false;
                // Idle/finished can still carry the previous job's 100% during start_grace.
                if has_job(status.state)
                    && let Some(p) = status.progress
                {
                    r.last_progress = Some(p);
                }
                r.in_job = has_job(status.state);
            }
            if matches!(
                status.state,
                PrinterState::Preparing
                    | PrinterState::Printing
                    | PrinterState::Paused
                    | PrinterState::Busy
            ) {
                r.saw_active = true;
            }
            r.saw_active
        };

        let Some(request) = self.lock_state().running_on(&device_id).cloned() else {
            return Ok(());
        };
        let since_start = now.0.saturating_sub(request.updated.0) as i128;
        let settled = saw_active || since_start >= self.config.start_grace.as_millis() as i128;

        match status.state {
            PrinterState::Error => {
                let why = status
                    .message
                    .clone()
                    .unwrap_or_else(|| "the printer reported an error".into());
                self.fail_running(&request, format!("the printer reported an error: {why}"))
                    .await
            }
            PrinterState::Finished if settled && status.job_cancelled => {
                self.move_to(
                    &request.id,
                    PrintRequestState::Cancelled,
                    Some("stopped on the printer".into()),
                    Actor::System,
                )
                .await
            }
            PrinterState::Finished if settled => self.finish_running(&request).await,
            PrinterState::Idle if settled => {
                let progress = self
                    .lock_runtime()
                    .get(&device_id)
                    .and_then(|r| r.last_progress);
                match progress {
                    Some(p) if p >= self.config.done_progress => {
                        self.finish_running(&request).await
                    }
                    other => {
                        let at = other
                            .map(|p| format!("{:.0}%", p * 100.0))
                            .unwrap_or_else(|| "an unknown progress".into());
                        self.fail_running(
                            &request,
                            format!(
                                "the printer went idle at {at} without reporting the job finished"
                            ),
                        )
                        .await
                    }
                }
            }
            _ => Ok(()),
        }
    }

    /// The printer has a job. If the server did not send it, find out whether a person started a queued file on
    /// the printer's screen. Callers hold `cmd`.
    async fn job_seen(&self, status: &DeviceStatus) -> Result<()> {
        let device_id = &status.device_id;
        let armed = match self.lock_state().active_on(device_id) {
            Some(r)
                if r.state == PrintRequestState::Running
                    || status.state == PrinterState::Preparing =>
            {
                return Ok(());
            }
            Some(r) => Some(r.id.clone()),
            None => None,
        };
        if let Some(id) = armed {
            // Armed means we haven't issued start yet. A print seen now used the confirmed bed,
            // even if it has already finished by the time our upload returns.
            self.back_to_queue(
                &id,
                "another job used the printer during upload; check the bed",
            )
            .await?;
        }
        let was_in_job = self.lock_runtime().get(device_id).is_some_and(|r| r.in_job);
        if !was_in_job {
            self.use_bed(device_id);
        }
        let file = status
            .job_file
            .as_deref()
            .map(|f| f.rsplit('/').next().unwrap_or(f));
        let started_here = file.and_then(|file| {
            self.lock_state()
                .queued_on(device_id)
                .into_iter()
                .find(|r| r.printer_file() == file)
                .map(|r| r.id.clone())
        });
        if let Some(id) = started_here {
            tracing::info!(request = %id, "a person started this queued print on the printer");
            self.move_to(&id, PrintRequestState::Armed, None, Actor::Person)
                .await?;
            self.move_to(&id, PrintRequestState::Running, None, Actor::System)
                .await?;
            self.reset_run(device_id);
        }
        self.drop_schedule(
            device_id,
            "the printer started a job before the scheduled time, so the bed is no longer known to be clear",
        )
        .await?;
        Ok(())
    }

    async fn fail_running(&self, request: &PrintRequest, reason: String) -> Result<()> {
        self.move_to(
            &request.id,
            PrintRequestState::Failed,
            Some(reason),
            Actor::System,
        )
        .await
    }

    /// Running -> Done, and take the grams off the spool in the printer, in one append so a crash cannot log
    /// one without the other.
    async fn finish_running(&self, request: &PrintRequest) -> Result<()> {
        if !request.state.can_become(PrintRequestState::Done) {
            return Err(PrintError::Refused(format!(
                "print request {} is {:?}",
                request.id, request.state
            )));
        }
        let mut events = vec![Event::PrintRequestMoved {
            request_id: request.id.clone(),
            to: PrintRequestState::Done,
            reason: None,
            by: Actor::System,
        }];
        match self.lock_state().spool_in(&request.device_id) {
            Some(spool) => events.push(Event::FilamentUsed {
                spool_id: spool.id.clone(),
                grams: request.summary.weight_g.max(0.0),
                request_id: Some(request.id.clone()),
            }),
            None => tracing::info!(
                request = %request.id,
                "no spool is recorded in the printer, so no filament was deducted"
            ),
        }
        self.commit(StreamId::PrintRequest(request.id.clone()), events)
            .await
    }

    /// Ask a printer for fresh status and settle it now (the watcher does this on a timer).
    pub async fn refresh_device(&self, device_id: &DeviceId) -> Result<()> {
        let device = self
            .devices
            .get(device_id)
            .ok_or_else(|| PrintError::NotFound(format!("device {device_id}")))?;
        let status = device.status().await.map_err(device_err)?;
        self.observe_status(status, Ts::now()).await
    }
}
