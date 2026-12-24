//! How much filament a print used, and the history of a spool.
//!
//! A finished print used its sliced weight. One that ended early used what its G-code extrudes up to the layer it
//! reached. The log keeps the facts behind every figure ([`PrintUse`]), so [`PrintManager::history_of`] can work a
//! spool's balance out again at any time, from the rows alone.

use crate::manager::{PrintManager, store_err};
use crate::state::State;
use crate::{PrintError, Result};
use physical_gcode::{FilamentByLayer, filament_by_layer};
use physical_types::device::{DeviceStatus, PrinterState};
use physical_types::event::{Actor, Event};
use physical_types::filament::{
    PrintReach, PrintUse, Spool, SpoolChange, SpoolEntry, SpoolHistory, UseBasis,
};
use physical_types::printing::{PrintRequest, PrintRequestState};
use physical_types::*;
use std::collections::{HashMap, HashSet};

/// Log how far a print is each time it got this much further.
const CHECKPOINT: f32 = 0.05;

/// How far `status` says `request` is. `None` when it is about another file, or a state in which printers report no
/// progress or an old one.
fn reach_in(status: &DeviceStatus, request: &PrintRequest) -> Option<PrintReach> {
    let same_file = status
        .job_file
        .as_deref()
        .is_none_or(|f| f.rsplit('/').next() == Some(request.printer_file().as_str()));
    let tells = matches!(
        status.state,
        PrinterState::Printing
            | PrinterState::Paused
            | PrinterState::Finished
            | PrinterState::Error
    );
    (same_file && tells).then_some(PrintReach {
        layer: status.layer,
        total_layers: status.total_layers,
        progress: status.progress,
    })
}

impl PrintManager {
    /// Remember how far the running print is. The furthest report counts, because a printer may reset its counters
    /// when a job is stopped.
    pub(crate) fn note_reach(&self, request: &PrintRequest, status: &DeviceStatus) {
        let Some(now) = reach_in(status, request) else {
            return;
        };
        let mut rt = self.lock_runtime();
        let r = rt.entry(request.device_id.clone()).or_default();
        r.reach = r.reach.further(now);
    }

    /// The furthest the running print is known to have got, before and after a restart of the server.
    fn reach_of(&self, request: &PrintRequest) -> PrintReach {
        let logged = self
            .lock_state()
            .reached
            .get(&request.id)
            .copied()
            .unwrap_or_default();
        let seen = self
            .lock_runtime()
            .get(&request.device_id)
            .map(|r| r.reach)
            .unwrap_or_default();
        logged.further(seen)
    }

    /// Log how far the running print is, if it got further than the last row by [`CHECKPOINT`]. Callers hold `cmd`.
    pub(crate) async fn checkpoint(&self, request: &PrintRequest) -> Result<()> {
        let reach = self.reach_of(request);
        let Some(share) = reach.share() else {
            return Ok(());
        };
        let logged = self.lock_state().reached.get(&request.id).copied();
        if logged
            .and_then(|l| l.share())
            .is_some_and(|before| share < before + CHECKPOINT)
        {
            return Ok(());
        }
        self.commit(
            StreamId::PrintRequest(request.id.clone()),
            vec![Event::PrintProgressed {
                request_id: request.id.clone(),
                reach,
            }],
        )
        .await
    }

    /// End a running print and take what it used off the spool in its printer, in one append so a crash cannot log
    /// one without the other. Callers hold `cmd`.
    pub(crate) async fn end_run(
        &self,
        request: &PrintRequest,
        to: PrintRequestState,
        reason: Option<String>,
        by: Actor,
    ) -> Result<()> {
        self.request_for_move(&request.id, to)?;
        let reach = self.reach_of(request);
        let (basis, grams) = self
            .grams_used(request, to == PrintRequestState::Done, reach)
            .await;
        let spool_id = self
            .lock_state()
            .spool_in(&request.device_id)
            .map(|s| s.id.clone());
        if spool_id.is_none() {
            tracing::info!(request = %request.id, "no spool is recorded in the printer, so no filament was deducted");
        }
        if grams.is_none() {
            tracing::warn!(request = %request.id, "nothing says how far this print got, so no filament was deducted");
        }
        self.commit(
            StreamId::PrintRequest(request.id.clone()),
            vec![
                // First, so that whoever hears of the end already knows the use.
                Event::PrintFilamentUsed {
                    usage: PrintUse {
                        request_id: request.id.clone(),
                        device_id: request.device_id.clone(),
                        spool_id,
                        reach,
                        basis,
                        grams,
                    },
                },
                Event::PrintRequestMoved {
                    request_id: request.id.clone(),
                    to,
                    reason,
                    by,
                },
            ],
        )
        .await
    }

    /// The grams a print used that finished (`whole`) or ended at `reach`.
    async fn grams_used(
        &self,
        request: &PrintRequest,
        whole: bool,
        reach: PrintReach,
    ) -> (UseBasis, Option<f32>) {
        let sliced = request.summary.weight_g.max(0.0);
        if whole {
            return (UseBasis::WholePrint, Some(sliced));
        }
        if let Some(layer) = reach.layer {
            match self.layers_of(request).await {
                Ok(layers) => {
                    if let Some(share) = layers.through(layer, reach.total_layers) {
                        return (UseBasis::Layer, Some(sliced * share));
                    }
                }
                Err(e) => {
                    tracing::warn!(request = %request.id, "the G-code could not be read to see what the print used: {e}")
                }
            }
        }
        match reach.progress {
            Some(p) => (UseBasis::Progress, Some(sliced * p.clamp(0.0, 1.0))),
            None => (UseBasis::Unknown, None),
        }
    }

    async fn layers_of(&self, request: &PrintRequest) -> Result<FilamentByLayer> {
        let data = self.fetch_verified(&request.gcode).await?;
        tokio::task::spawn_blocking(move || filament_by_layer(&String::from_utf8_lossy(&data)))
            .await
            .map_err(|e| PrintError::Other(format!("reading the G-code did not finish: {e}")))
    }

    /// Everything the log says about a spool, also a removed one, and its balance worked out again. Reads the whole
    /// log and changes nothing.
    pub(crate) async fn history_of(&self, id: &SpoolId) -> Result<SpoolHistory> {
        const PAGE: usize = 1000;
        let mut state = State::default();
        let mut spool: Option<Spool> = None;
        let mut entries: Vec<SpoolEntry> = Vec::new();
        let mut accounted: HashSet<PrintRequestId> = HashSet::new();
        let mut last_status: HashMap<DeviceId, DeviceStatus> = HashMap::new();
        loop {
            let rows = self
                .store
                .read_all(state.applied_seq, PAGE)
                .await
                .map_err(store_err)?;
            let Some(last) = rows.last().map(|r| r.seq) else {
                break;
            };
            for row in &rows {
                let change = match &row.event {
                    Event::SpoolAdded { spool } if &spool.id == id => Some(SpoolChange::Added {
                        initial_g: spool.initial_g,
                    }),
                    Event::SpoolLoaded {
                        spool_id,
                        device_id,
                    } if spool_id == id => Some(match device_id {
                        Some(device_id) => SpoolChange::Loaded {
                            device_id: device_id.clone(),
                        },
                        None => SpoolChange::Unloaded,
                    }),
                    Event::SpoolWeighed {
                        spool_id,
                        previous_g,
                        note,
                        by,
                        ..
                    } if spool_id == id => Some(SpoolChange::Weighed {
                        previous_g: *previous_g,
                        note: note.clone(),
                        by: by.clone(),
                    }),
                    Event::SpoolRemoved { spool_id } if spool_id == id => {
                        Some(SpoolChange::Removed)
                    }
                    Event::PrintFilamentUsed { usage } => {
                        accounted.insert(usage.request_id.clone());
                        if usage.spool_id.as_ref() == Some(id) {
                            Some(self.print_line(&state, usage).await)
                        } else {
                            None
                        }
                    }
                    Event::FilamentUsed {
                        spool_id,
                        grams,
                        request_id,
                    } if spool_id == id => Some(SpoolChange::Print {
                        title: request_id
                            .as_ref()
                            .and_then(|r| state.requests.get(r))
                            .map(|r| r.title.clone()),
                        request_id: request_id.clone(),
                        grams: Some(*grams),
                        recalculated_g: Some(*grams),
                        basis: Some(UseBasis::WholePrint),
                        reach: None,
                    }),
                    // Before `PrintFilamentUsed`, a print that ended early left no row about its filament. The
                    // printer's last status may still say how far it got.
                    Event::PrintRequestMoved { request_id, to, .. }
                        if matches!(
                            to,
                            PrintRequestState::Failed | PrintRequestState::Cancelled
                        ) && !accounted.contains(request_id) =>
                    {
                        let ran = state.requests.get(request_id).filter(|r| {
                            r.state == PrintRequestState::Running
                                && state.spool_in(&r.device_id).is_some_and(|s| &s.id == id)
                        });
                        match ran {
                            None => None,
                            Some(request) => {
                                let reach = last_status
                                    .get(&request.device_id)
                                    .filter(|s| {
                                        matches!(
                                            s.state,
                                            PrinterState::Finished | PrinterState::Error
                                        ) && s.job_file.is_some()
                                    })
                                    .and_then(|s| reach_in(s, request));
                                let recalculated_g = match reach {
                                    Some(reach) => self.grams_used(request, false, reach).await.1,
                                    None => None,
                                };
                                Some(SpoolChange::Print {
                                    request_id: Some(request_id.clone()),
                                    title: Some(request.title.clone()),
                                    grams: None,
                                    recalculated_g,
                                    basis: None,
                                    reach,
                                })
                            }
                        }
                    }
                    Event::DeviceStateChanged { status } => {
                        last_status.insert(status.device_id.clone(), status.clone());
                        None
                    }
                    _ => None,
                };
                state.apply(row);
                if let Some(now) = state.spools.get(id) {
                    spool = Some(now.clone());
                }
                if let (Some(change), Some(spool)) = (change, &spool) {
                    entries.push(SpoolEntry {
                        ts: row.ts,
                        change,
                        remaining_g: spool.remaining_g,
                    });
                }
            }
            state.applied_seq = last;
        }
        let spool = spool.ok_or_else(|| PrintError::NotFound(format!("spool {id}")))?;
        let (recalculated_g, unknown_prints) = recalculate(&spool, &entries);
        Ok(SpoolHistory {
            spool,
            entries,
            recalculated_g,
            unknown_prints,
        })
    }

    async fn print_line(&self, state: &State, usage: &PrintUse) -> SpoolChange {
        let request = state.requests.get(&usage.request_id);
        let again = match request {
            Some(r) => {
                let whole = usage.basis == UseBasis::WholePrint;
                let (basis, grams) = self.grams_used(r, whole, usage.reach).await;
                // A worse basis means the G-code is gone. The logged figure is the better one then.
                if basis == usage.basis {
                    grams
                } else {
                    usage.grams
                }
            }
            None => usage.grams,
        };
        SpoolChange::Print {
            request_id: Some(usage.request_id.clone()),
            title: request.map(|r| r.title.clone()),
            grams: usage.grams,
            recalculated_g: again,
            basis: Some(usage.basis),
            reach: Some(usage.reach),
        }
    }
}

/// The balance from the last weighing (or the weight when new) and the prints since, and how many of those are unknown.
fn recalculate(spool: &Spool, entries: &[SpoolEntry]) -> (f32, u32) {
    let (mut left, mut unknown) = (spool.initial_g, 0);
    for entry in entries {
        match &entry.change {
            SpoolChange::Weighed { .. } => (left, unknown) = (entry.remaining_g, 0),
            SpoolChange::Print {
                grams,
                recalculated_g,
                ..
            } => match recalculated_g.or(*grams) {
                Some(g) => left = (left - g).max(0.0),
                None => unknown += 1,
            },
            _ => {}
        }
    }
    (left, unknown)
}
