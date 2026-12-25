//! The projection: print requests, the queue order and the spools, rebuilt from the event log.
//!
//! [`State::apply`] is the single place an event changes anything. The manager appends events and then applies
//! the stored rows it got back; opening a manager applies the whole log. So a replay always ends in the same
//! state as the live run that wrote the log. `apply` trusts the log: validation happens before an event is
//! written, never when it is read.

use physical_types::device::PrinterState;
use physical_types::event::{Event, StoredEvent};
use physical_types::filament::{PrintReach, Spool};
use physical_types::printing::{PrintRequest, PrintRequestState, ScheduledStart};
use physical_types::*;
use std::collections::{BTreeMap, HashMap, HashSet};

#[derive(Clone, Debug, Default, PartialEq)]
pub(crate) struct State {
    pub requests: BTreeMap<PrintRequestId, PrintRequest>,
    /// The queue, first to print first. Exactly the requests whose state is `Queued`.
    pub order: Vec<PrintRequestId>,
    pub spools: BTreeMap<SpoolId, Spool>,
    /// Confirmed later starts, one per printer. Only ever for a request that is `Queued`.
    pub scheduled: BTreeMap<DeviceId, ScheduledStart>,
    /// How far each running print was when that was last logged.
    pub reached: BTreeMap<PrintRequestId, PrintReach>,
    /// The last printer state that was logged per device (changes only, never progress ticks).
    pub device_states: HashMap<DeviceId, PrinterState>,
    /// Highest `seq` applied; makes `apply` idempotent.
    pub applied_seq: i64,
}

impl State {
    /// `wanted`, or `wanted-2`, `wanted-3`, ...: the first name no other request for `device_id` ever had.
    /// The file of one that ended may still be on the printer.
    pub fn free_file_name(&self, device_id: &DeviceId, wanted: &str) -> String {
        let taken: HashSet<String> = self
            .requests
            .values()
            .filter(|r| &r.device_id == device_id)
            .map(PrintRequest::printer_file)
            .collect();
        let mut name = wanted.to_owned();
        let mut n = 2;
        while taken.contains(&format!("{name}.gcode")) {
            name = format!("{wanted}-{n}");
            n += 1;
        }
        name
    }

    pub fn apply(&mut self, row: &StoredEvent) {
        if row.seq <= self.applied_seq {
            return;
        }
        self.applied_seq = row.seq;
        match &row.event {
            Event::PrintRequestFiled { request } => {
                self.requests.insert(request.id.clone(), request.clone());
                if request.state == PrintRequestState::Queued {
                    self.order.push(request.id.clone());
                }
            }
            Event::PrintRequestMoved {
                request_id,
                to,
                reason,
                ..
            } => {
                if let Some(r) = self.requests.get_mut(request_id) {
                    let from = r.state;
                    r.state = *to;
                    r.updated = row.ts;
                    if to.is_terminal() {
                        self.reached.remove(request_id);
                    }
                    // `reason` is why it ended badly, or why a start did not happen; a new start clears it.
                    let not_started =
                        from == PrintRequestState::Armed && *to == PrintRequestState::Queued;
                    if not_started || (to.is_terminal() && *to != PrintRequestState::Done) {
                        r.reason = reason.clone();
                    } else if *to == PrintRequestState::Armed {
                        r.reason = None;
                    }
                    if not_started {
                        // It was about to print, so it is next again.
                        self.order.retain(|i| i != request_id);
                        self.order.insert(0, request_id.clone());
                    } else if *to == PrintRequestState::Queued {
                        if !self.order.contains(request_id) {
                            self.order.push(request_id.clone());
                        }
                    } else if from == PrintRequestState::Queued {
                        self.order.retain(|i| i != request_id);
                        self.scheduled.retain(|_, s| &s.request_id != request_id);
                    }
                }
            }
            Event::PrintQueueReordered { order, .. } => {
                let mut next: Vec<PrintRequestId> = order
                    .iter()
                    .filter(|i| self.order.contains(i))
                    .fold(Vec::new(), |mut acc, i| {
                        if !acc.contains(i) {
                            acc.push(i.clone());
                        }
                        acc
                    });
                for i in &self.order {
                    if !next.contains(i) {
                        next.push(i.clone());
                    }
                }
                self.order = next;
            }
            Event::PrintStartScheduled { start } => {
                self.scheduled
                    .insert(start.device_id.clone(), start.clone());
            }
            Event::PrintStartUnscheduled { device_id, .. } => {
                self.scheduled.remove(device_id);
            }
            Event::PrintProgressed { request_id, reach } => {
                self.reached.insert(request_id.clone(), *reach);
            }
            Event::SpoolAdded { spool } => {
                self.spools.insert(spool.id.clone(), spool.clone());
            }
            Event::SpoolLoaded {
                spool_id,
                device_id,
            } => {
                if let Some(dev) = device_id {
                    // A printer holds one spool: whatever was in it comes out.
                    for s in self.spools.values_mut() {
                        if s.loaded_in.as_ref() == Some(dev) && &s.id != spool_id {
                            s.loaded_in = None;
                        }
                    }
                }
                if let Some(s) = self.spools.get_mut(spool_id) {
                    s.loaded_in = device_id.clone();
                }
            }
            Event::FilamentUsed {
                spool_id, grams, ..
            } => self.deduct(spool_id, *grams),
            Event::PrintFilamentUsed { usage } => {
                if let (Some(spool_id), Some(grams)) = (&usage.spool_id, usage.grams) {
                    self.deduct(spool_id, grams);
                }
            }
            Event::SpoolWeighed {
                spool_id,
                remaining_g,
                ..
            } => {
                if let Some(s) = self.spools.get_mut(spool_id) {
                    s.remaining_g = *remaining_g;
                }
            }
            Event::SpoolRemoved { spool_id } => {
                self.spools.remove(spool_id);
            }
            Event::DeviceStateChanged { status } => {
                self.device_states
                    .insert(status.device_id.clone(), status.state);
            }
            _ => {}
        }
    }

    fn deduct(&mut self, spool_id: &SpoolId, grams: f32) {
        if let Some(s) = self.spools.get_mut(spool_id) {
            s.remaining_g = (s.remaining_g - grams.max(0.0)).max(0.0);
        }
    }

    pub fn queued_on(&self, device_id: &DeviceId) -> Vec<&PrintRequest> {
        self.order
            .iter()
            .filter_map(|i| self.requests.get(i))
            .filter(|r| &r.device_id == device_id)
            .collect()
    }

    /// The request whose file is called `file` on the printer, in any state; the newest if old names repeat.
    pub fn request_of_file(&self, device_id: &DeviceId, file: &str) -> Option<&PrintRequest> {
        self.requests
            .values()
            .filter(|r| &r.device_id == device_id && r.printer_file() == file)
            .max_by_key(|r| r.created.0)
    }

    /// The request that is armed or running on the printer, if any.
    pub fn active_on(&self, device_id: &DeviceId) -> Option<&PrintRequest> {
        self.requests.values().find(|r| {
            &r.device_id == device_id
                && matches!(
                    r.state,
                    PrintRequestState::Armed | PrintRequestState::Running
                )
        })
    }

    pub fn running_on(&self, device_id: &DeviceId) -> Option<&PrintRequest> {
        self.requests
            .values()
            .find(|r| &r.device_id == device_id && r.state == PrintRequestState::Running)
    }

    pub fn spool_in(&self, device_id: &DeviceId) -> Option<&Spool> {
        self.spools
            .values()
            .find(|s| s.loaded_in.as_ref() == Some(device_id))
    }
}
