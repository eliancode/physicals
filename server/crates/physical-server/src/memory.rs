//! The server's own lines in the memory of the physical world: every print that ends, so "what has been printed" is
//! complete even when no agent was there to write it down. Agents add how it turned out (`record_observation`).
//!
//! With the opt-in print log on (`[print_log]`), it also writes each print's `print` line there (see `print_log`), and
//! with `photos = true` it has the print photographed from its start to its end (see `photos`).
//!
//! It listens to the live event feed. A print that ends while the server is down is not recorded.

use crate::photos::PrintPhotos;
use physical_device::DeviceLookup;
use physical_printing::PrintService;
use physical_store::EventStore;
use physical_tools::{
    Observation, ObservationKind, ObservedBy, PrintLog, PrintLogEntry, PrintOutcome, PrintRecord,
    WorldLog,
};
use physical_types::PrintRequestId;
use physical_types::Ts;
use physical_types::event::Event;
use physical_types::filament::PrintUse;
use physical_types::printing::{PrintRequest, PrintRequestState};
use std::sync::Arc;
use tokio::sync::broadcast::error::RecvError;
use tracing::warn;

pub struct PrintLogger {
    world: Arc<WorldLog>,
    printing: Arc<dyn PrintService>,
    /// Names the printer on a print line.
    devices: Arc<dyn DeviceLookup>,
    /// `None` when the print log is off.
    print_log: Option<Arc<PrintLog>>,
    /// `None` unless the person switched photos on.
    photos: Option<Arc<PrintPhotos>>,
}

impl PrintLogger {
    pub fn new(
        world: Arc<WorldLog>,
        printing: Arc<dyn PrintService>,
        devices: Arc<dyn DeviceLookup>,
        print_log: Option<Arc<PrintLog>>,
        photos: Option<Arc<PrintPhotos>>,
    ) -> Arc<Self> {
        Arc::new(Self {
            world,
            printing,
            devices,
            print_log,
            photos,
        })
    }

    /// Run until the process exits.
    pub fn spawn(self: &Arc<Self>, events: Arc<dyn EventStore>) {
        let me = self.clone();
        let mut rx = events.subscribe();
        tokio::spawn(async move {
            if let Some(photos) = &me.photos {
                photos.resume().await;
            }
            // What a print used is logged just before it ends.
            let mut used: Option<PrintUse> = None;
            loop {
                match rx.recv().await {
                    Ok(row) => match row.event {
                        Event::PrintFilamentUsed { usage } => used = Some(usage),
                        Event::PrintRequestMoved {
                            request_id,
                            to,
                            reason,
                            ..
                        } => {
                            let used_g = used
                                .take_if(|u| u.request_id == request_id)
                                .and_then(|u| u.grams);
                            me.moved(&request_id, to, reason, used_g).await;
                        }
                        _ => {}
                    },
                    Err(RecvError::Lagged(n)) => {
                        warn!(
                            "missed {n} events; prints that ended among them are not in the memory"
                        )
                    }
                    Err(RecvError::Closed) => return,
                }
            }
        });
    }

    /// `to` and `reason` come from the event: the log is heard a moment before the print manager shows the new
    /// state. A cancel with a reason stopped a running print; without one, the request only left the queue and
    /// nothing was printed.
    async fn moved(
        &self,
        id: &PrintRequestId,
        to: PrintRequestState,
        reason: Option<String>,
        used_g: Option<f32>,
    ) {
        use PrintRequestState::*;
        if let Some(photos) = &self.photos {
            if to == Running {
                match self.printing.get(id).await {
                    Ok(req) => photos.start(req).await,
                    Err(e) => warn!(request = %id, "a print started but could not be read: {e}"),
                }
            } else if to.is_terminal() {
                photos.stop(id);
            }
        }
        if !(matches!(to, Done | Failed) || (to == Cancelled && reason.is_some())) {
            return;
        }
        let req = match self.printing.get(id).await {
            Ok(r) => r,
            Err(e) => {
                warn!(request = %id, "a print ended but could not be read for the memory: {e}");
                return;
            }
        };
        let mut obs = Observation::new(
            ObservedBy::Server,
            ObservationKind::Print,
            ended_text(&req, to, reason.as_deref()),
        );
        obs.print_request_id = Some(req.id.clone());
        if let Err(e) = self.world.append(&obs).await {
            warn!(request = %id, "recording the print in the memory failed: {e}");
        }
        if let Some(log) = &self.print_log {
            self.log_print(log, &req, to, reason, used_g).await;
        }
        if let Some(photos) = self.photos.clone() {
            tokio::spawn(async move { photos.after_print(&req).await });
        }
    }

    /// The print's line in the print log. What the server cannot look up stays null.
    async fn log_print(
        &self,
        log: &PrintLog,
        req: &PrintRequest,
        to: PrintRequestState,
        reason: Option<String>,
        used_g: Option<f32>,
    ) {
        let Some(outcome) = PrintOutcome::of(to) else {
            return;
        };
        let device = self.devices.get(&req.device_id).map(|d| d.info().clone());
        let spool = match &req.spool_id {
            None => None,
            Some(id) => match self.printing.spools().await {
                Ok(spools) => spools.into_iter().find(|s| &s.id == id),
                Err(e) => {
                    warn!(request = %req.id, "the spool of a print could not be read for the print log: {e}");
                    None
                }
            },
        };
        let mut record = PrintRecord::new(
            req,
            outcome,
            reason,
            device.as_ref(),
            spool.as_ref(),
            Ts::now(),
        );
        record.used_g = used_g;
        if let Err(e) = log.append(&PrintLogEntry::Print(Box::new(record))).await {
            warn!(request = %req.id, "recording the print in the print log failed: {e}");
        }
    }
}

/// One line a person or agent can read at a glance. Only what the server knows: it cannot see the part.
fn ended_text(req: &PrintRequest, to: PrintRequestState, reason: Option<&str>) -> String {
    let what = format!(
        "\"{}\" on {} ({:.0} g {}, ~{} min)",
        req.title,
        req.device_id,
        req.summary.weight_g,
        req.summary.material,
        req.summary.time_s.div_ceil(60)
    );
    let mut text = match to {
        PrintRequestState::Done => {
            format!("Printed {what}. How it turned out is not recorded yet.")
        }
        PrintRequestState::Failed => format!(
            "Print FAILED: {what}: {}",
            reason.unwrap_or("no reason was recorded")
        ),
        _ => format!(
            "Print stopped part-way: {what}: {}",
            reason.unwrap_or("no reason was recorded")
        ),
    };
    if text.chars().count() > 500 {
        text = text.chars().take(499).collect::<String>() + "…";
    }
    text
}

#[cfg(test)]
mod tests {
    use super::*;
    use physical_api::fakes::{FakeDevices, FakePrinter, FakePrinting};
    use physical_device::PrinterDevice;
    use physical_types::event::Actor;
    use physical_types::{BlobRef, DeviceId};

    fn setup() -> (
        Arc<PrintLogger>,
        Arc<WorldLog>,
        Arc<FakePrinting>,
        tempfile::TempDir,
    ) {
        let dir = tempfile::tempdir().unwrap();
        let world = Arc::new(WorldLog::new(dir.path().join("observations.jsonl")));
        let printing = Arc::new(FakePrinting::default());
        let devices = Arc::new(FakeDevices::default());
        (
            PrintLogger::new(world.clone(), printing.clone(), devices, None, None),
            world,
            printing,
            dir,
        )
    }

    fn request(printing: &FakePrinting, title: &str) -> PrintRequestId {
        let blob = BlobRef {
            sha256: "a".repeat(64),
            size: 1,
            name: None,
            media_type: None,
        };
        printing
            .seed_request(&DeviceId::from("cc2"), title, blob)
            .id
    }

    #[tokio::test]
    async fn prints_that_ran_are_recorded_and_queue_drops_are_not() {
        let (logger, world, printing, _dir) = setup();
        let egg = request(&printing, "Egg");
        let hook = request(&printing, "Hook");
        let dropped = request(&printing, "Dropped");
        printing.cancel(&dropped, Actor::Person).await.unwrap();

        logger
            .moved(&egg, PrintRequestState::Done, None, None)
            .await;
        logger
            .moved(
                &hook,
                PrintRequestState::Failed,
                Some("nozzle clog".into()),
                Some(3.2),
            )
            .await;
        logger
            .moved(&dropped, PrintRequestState::Cancelled, None, None)
            .await;
        logger
            .moved(&egg, PrintRequestState::Queued, None, None)
            .await;

        let all = world.read().await.unwrap();
        assert_eq!(all.len(), 2, "{all:?}");
        assert_eq!(all[0].by, ObservedBy::Server);
        assert_eq!(all[0].kind, ObservationKind::Print);
        assert!(all[0].project.is_none());
        assert_eq!(all[0].print_request_id.as_ref(), Some(&egg));
        assert!(
            all[0].text.starts_with("Printed \"Egg\" on cc2"),
            "{}",
            all[0].text
        );
        assert!(
            all[1].text.starts_with("Print FAILED: \"Hook\"")
                && all[1].text.ends_with("nozzle clog"),
            "{}",
            all[1].text
        );
    }

    #[tokio::test]
    async fn a_stopped_print_says_so() {
        let (logger, world, printing, _dir) = setup();
        let egg = request(&printing, "Egg");
        logger
            .moved(
                &egg,
                PrintRequestState::Cancelled,
                Some("stopped by the person".into()),
                None,
            )
            .await;
        let all = world.read().await.unwrap();
        assert!(
            all[0].text.starts_with("Print stopped part-way"),
            "{}",
            all[0].text
        );
    }

    /// The print log on, with one printer the fakes know: `cc2`, named "Centauri Carbon 2".
    fn setup_with_print_log() -> (
        Arc<PrintLogger>,
        Arc<FakePrinting>,
        Arc<PrintLog>,
        tempfile::TempDir,
    ) {
        let dir = tempfile::tempdir().unwrap();
        let world = Arc::new(WorldLog::new(dir.path().join("observations.jsonl")));
        let printing = Arc::new(FakePrinting::default());
        let printer: Arc<dyn PrinterDevice> = FakePrinter::new("cc2", "Centauri Carbon 2");
        let devices = Arc::new(FakeDevices::new(vec![printer]));
        let log = Arc::new(PrintLog::new(dir.path().join("print-log.jsonl")));
        (
            PrintLogger::new(world, printing.clone(), devices, Some(log.clone()), None),
            printing,
            log,
            dir,
        )
    }

    #[tokio::test]
    async fn a_print_that_ends_is_logged_with_its_metadata_when_the_log_is_on() {
        let (logger, printing, log, _dir) = setup_with_print_log();
        let egg = request(&printing, "Egg");
        let hook = request(&printing, "Hook");
        logger
            .moved(&egg, PrintRequestState::Done, None, None)
            .await;
        logger
            .moved(
                &hook,
                PrintRequestState::Failed,
                Some("nozzle clog".into()),
                Some(3.2),
            )
            .await;

        let lines = log.read().await.unwrap();
        assert_eq!(lines.len(), 2);
        let PrintLogEntry::Print(done) = &lines[0] else {
            panic!("a print line, got {:?}", lines[0]);
        };
        assert_eq!(done.request_id, egg.to_string());
        assert_eq!(done.title, "Egg");
        assert_eq!(done.outcome, PrintOutcome::Done);
        assert!(done.reason.is_none());
        assert_eq!(done.printer.device_id, "cc2");
        assert_eq!(done.printer.name.as_deref(), Some("Centauri Carbon 2"));
        assert_eq!(done.printer.model.as_deref(), Some("Fake Printer"));
        assert_eq!(done.filament.material, "PLA");
        assert!(done.filament.spool_id.is_none() && done.filament.color.is_none());
        assert_eq!(done.preset.family, "fake");
        assert!(done.settings_changed.is_empty());
        assert_eq!(done.weight_g, 12.5);
        assert_eq!(done.print_time_s.estimated, 1800);
        assert!(done.print_time_s.actual.is_none());
        assert!(done.size_mm.is_none());

        let PrintLogEntry::Print(failed) = &lines[1] else {
            panic!("a print line, got {:?}", lines[1]);
        };
        assert_eq!(failed.outcome, PrintOutcome::Failed);
        assert_eq!(failed.reason.as_deref(), Some("nozzle clog"));
        assert_eq!((failed.weight_g, failed.used_g), (12.5, Some(3.2)));
    }

    #[tokio::test]
    async fn the_filament_a_stopped_print_used_reaches_its_line() {
        use physical_types::StreamId;
        use physical_types::filament::{PrintReach, UseBasis};
        let (logger, printing, log, _dir) = setup_with_print_log();
        let events = Arc::new(physical_api::fakes::FakeEventStore::default());
        logger.spawn(events.clone());
        let hook = request(&printing, "Hook");
        let egg = request(&printing, "Egg");
        let moved = |id: &PrintRequestId| Event::PrintRequestMoved {
            request_id: id.clone(),
            to: PrintRequestState::Cancelled,
            reason: Some("stopped on the printer".into()),
            by: Actor::System,
        };
        let usage = PrintUse {
            request_id: hook.clone(),
            device_id: DeviceId::from("cc2"),
            spool_id: None,
            reach: PrintReach::default(),
            basis: UseBasis::Layer,
            grams: Some(4.5),
        };
        events
            .append(
                &StreamId::PrintRequest(hook.clone()),
                vec![
                    Event::PrintFilamentUsed { usage },
                    moved(&hook),
                    moved(&egg),
                ],
            )
            .await
            .unwrap();
        until("both lines", async || log.read().await.unwrap().len() == 2).await;
        let used: Vec<_> = log
            .read()
            .await
            .unwrap()
            .into_iter()
            .map(|e| match e {
                PrintLogEntry::Print(p) => p.used_g,
                other => panic!("a print line, got {other:?}"),
            })
            .collect();
        assert_eq!(used, [Some(4.5), None], "one print's use is not another's");
    }

    #[tokio::test]
    async fn nothing_is_written_to_the_print_log_when_it_is_off() {
        let (logger, world, printing, dir) = setup();
        let egg = request(&printing, "Egg");
        logger
            .moved(&egg, PrintRequestState::Done, None, None)
            .await;
        assert_eq!(
            world.read().await.unwrap().len(),
            1,
            "the memory still gets it"
        );
        assert!(!dir.path().join("print-log.jsonl").exists());
    }

    async fn until(what: &str, mut ok: impl AsyncFnMut() -> bool) {
        for _ in 0..200 {
            if ok().await {
                return;
            }
            tokio::time::sleep(std::time::Duration::from_millis(10)).await;
        }
        panic!("never happened: {what}");
    }

    /// The print log with photos every `every`, and one printer `cc2` whose camera works.
    fn setup_with_photos(
        every: Option<std::time::Duration>,
    ) -> (
        Arc<PrintLogger>,
        Arc<FakePrinting>,
        Arc<PrintLog>,
        tempfile::TempDir,
    ) {
        let dir = tempfile::tempdir().unwrap();
        let world = Arc::new(WorldLog::new(dir.path().join("observations.jsonl")));
        let printing = Arc::new(FakePrinting::default());
        let printer = FakePrinter::new("cc2", "Centauri Carbon 2");
        printer.set_camera(Some("jpeg".into()));
        let devices = Arc::new(FakeDevices::new(vec![printer]));
        let log = Arc::new(
            PrintLog::new(dir.path().join("print-log.jsonl")).with_folder(dir.path().join("log")),
        );
        let photos = PrintPhotos::new(log.clone(), printing.clone(), devices.clone(), every);
        (
            PrintLogger::new(
                world,
                printing.clone(),
                devices,
                Some(log.clone()),
                Some(photos),
            ),
            printing,
            log,
            dir,
        )
    }

    async fn photo_names(log: &PrintLog, id: &PrintRequestId) -> Vec<String> {
        let Some(dir) = log.photos_dir(id.as_str()).await else {
            return vec![];
        };
        std::fs::read_dir(dir)
            .unwrap()
            .map(|e| e.unwrap().file_name().into_string().unwrap())
            .collect()
    }

    #[tokio::test]
    async fn a_print_is_photographed_while_it_runs_and_once_after_it() {
        let every = std::time::Duration::from_millis(20);
        let (logger, printing, log, dir) = setup_with_photos(Some(every));
        let egg = request(&printing, "Egg");
        assert!(!dir.path().join("log").exists(), "no photos while it waits");
        printing
            .start_request(&egg, true, true, false)
            .await
            .unwrap();
        logger
            .moved(&egg, PrintRequestState::Running, None, None)
            .await;
        until("a photo of the running print", async || {
            !photo_names(&log, &egg).await.is_empty()
        })
        .await;
        logger
            .moved(&egg, PrintRequestState::Done, None, None)
            .await;
        until("the photo after the print", async || {
            photo_names(&log, &egg)
                .await
                .contains(&physical_tools::AFTER_PRINT_PHOTO.to_string())
        })
        .await;
        // Let a photo that was already being taken land, then nothing more may come.
        tokio::time::sleep(every * 2).await;
        for name in photo_names(&log, &egg).await {
            std::fs::remove_file(log.photos_dir(egg.as_str()).await.unwrap().join(name)).unwrap();
        }
        tokio::time::sleep(every * 10).await;
        assert!(
            photo_names(&log, &egg).await.is_empty(),
            "the camera is left alone once the print is over"
        );
    }

    #[tokio::test]
    async fn the_photos_stop_even_when_the_end_of_the_print_is_not_heard() {
        let every = std::time::Duration::from_millis(20);
        let (logger, printing, log, _dir) = setup_with_photos(Some(every));
        let egg = request(&printing, "Egg");
        printing
            .start_request(&egg, true, true, false)
            .await
            .unwrap();
        logger
            .moved(&egg, PrintRequestState::Running, None, None)
            .await;
        until("a photo of the running print", async || {
            !photo_names(&log, &egg).await.is_empty()
        })
        .await;
        printing.cancel(&egg, Actor::Person).await.unwrap();
        tokio::time::sleep(every * 2).await;
        for name in photo_names(&log, &egg).await {
            std::fs::remove_file(log.photos_dir(egg.as_str()).await.unwrap().join(name)).unwrap();
        }
        tokio::time::sleep(every * 10).await;
        assert!(photo_names(&log, &egg).await.is_empty());
    }

    #[tokio::test]
    async fn with_no_interval_there_is_only_the_photo_after_the_print() {
        let (logger, printing, log, _dir) = setup_with_photos(None);
        let egg = request(&printing, "Egg");
        printing
            .start_request(&egg, true, true, false)
            .await
            .unwrap();
        logger
            .moved(&egg, PrintRequestState::Running, None, None)
            .await;
        logger
            .moved(&egg, PrintRequestState::Done, None, None)
            .await;
        until("the photo after the print", async || {
            !photo_names(&log, &egg).await.is_empty()
        })
        .await;
        assert_eq!(
            photo_names(&log, &egg).await,
            [physical_tools::AFTER_PRINT_PHOTO]
        );
    }

    #[tokio::test]
    async fn a_print_that_was_running_before_a_restart_is_picked_up() {
        let every = std::time::Duration::from_millis(20);
        let (logger, printing, log, _dir) = setup_with_photos(Some(every));
        let egg = request(&printing, "Egg");
        let waiting = request(&printing, "Waiting");
        printing
            .start_request(&egg, true, true, false)
            .await
            .unwrap();
        logger.spawn(Arc::new(physical_api::fakes::FakeEventStore::default()));
        until("a photo of the running print", async || {
            !photo_names(&log, &egg).await.is_empty()
        })
        .await;
        assert!(log.photos_dir(waiting.as_str()).await.is_none());
    }
}
