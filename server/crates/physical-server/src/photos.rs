//! The opt-in photos of each print (`[print_log] photos`): one every `photo_every_s` seconds while the print runs, and
//! one when it is over, saved in the print's own folder (see `physical_tools::PrintLog`).
//!
//! The camera sees the person's room, so this is built to stop by itself: it only ever photographs a print this
//! server started, and before each photo it asks the print manager whether that print still runs. The photos go to
//! the local disk and nowhere else.

use physical_device::DeviceLookup;
use physical_printing::PrintService;
use physical_tools::PrintLog;
use physical_types::printing::{PrintRequest, PrintRequestState};
use physical_types::{PrintRequestId, Ts};
use std::collections::HashMap;
use std::sync::{Arc, Mutex};
use std::time::Duration;
use tokio_util::sync::CancellationToken;
use tracing::warn;

/// The photo after a print is the one worth most, so a camera that does not answer is asked again.
const AFTER_PRINT_TRIES: u32 = 3;
const AFTER_PRINT_RETRY: Duration = Duration::from_secs(5);

pub struct PrintPhotos {
    log: Arc<PrintLog>,
    printing: Arc<dyn PrintService>,
    devices: Arc<dyn DeviceLookup>,
    /// `None`: only the photo after the print.
    every: Option<Duration>,
    running: Mutex<HashMap<PrintRequestId, CancellationToken>>,
}

impl PrintPhotos {
    pub fn new(
        log: Arc<PrintLog>,
        printing: Arc<dyn PrintService>,
        devices: Arc<dyn DeviceLookup>,
        every: Option<Duration>,
    ) -> Arc<Self> {
        Arc::new(Self {
            log,
            printing,
            devices,
            every,
            running: Mutex::default(),
        })
    }

    fn running(&self) -> std::sync::MutexGuard<'_, HashMap<PrintRequestId, CancellationToken>> {
        self.running.lock().unwrap_or_else(|e| e.into_inner())
    }

    /// Pick up the prints that were already running when the server started.
    pub async fn resume(self: &Arc<Self>) {
        match self.printing.queue().await {
            Ok(view) => {
                for req in view.active {
                    if req.state == PrintRequestState::Running {
                        self.start(req).await;
                    }
                }
            }
            Err(e) => warn!("the running prints could not be read, so they get no photos: {e}"),
        }
    }

    /// The print runs now: photograph it until it ends.
    pub async fn start(self: &Arc<Self>, req: PrintRequest) {
        if let Err(e) = self.log.create_photos_dir(&req).await {
            warn!(request = %req.id, "the folder for the print's photos could not be made: {e}");
        }
        let Some(every) = self.every else { return };
        let stop = CancellationToken::new();
        if let Some(earlier) = self.running().insert(req.id.clone(), stop.clone()) {
            earlier.cancel();
        }
        let me = self.clone();
        tokio::spawn(async move {
            let mut tick = tokio::time::interval(every);
            tick.set_missed_tick_behavior(tokio::time::MissedTickBehavior::Delay);
            // A camera that stays off is reported once, not every few seconds.
            let mut failing = false;
            loop {
                tokio::select! {
                    biased;
                    _ = stop.cancelled() => return,
                    _ = tick.tick() => {}
                }
                // The news that it ended can be missed; the camera must not go on then. `Armed` is here because the
                // event of a start is heard a moment before the print manager shows it.
                use PrintRequestState::{Armed, Running};
                match me.printing.get(&req.id).await {
                    Ok(now) if matches!(now.state, Armed | Running) => {}
                    _ => return,
                }
                let saved = match me.shoot(&req).await {
                    Ok(jpeg) => me
                        .log
                        .save_photo(&req, Ts::now(), &jpeg)
                        .await
                        .map_err(|e| e.to_string()),
                    Err(e) => Err(e),
                };
                if let Err(e) = &saved
                    && !failing
                {
                    warn!(request = %req.id, "no photo of the running print, will keep trying: {e}");
                }
                failing = saved.is_err();
            }
        });
    }

    /// The print no longer runs: take no more photos of it.
    pub fn stop(&self, id: &PrintRequestId) {
        if let Some(stop) = self.running().remove(id) {
            stop.cancel();
        }
    }

    /// The one photo of a print that is over.
    pub async fn after_print(&self, req: &PrintRequest) {
        for attempt in 1..=AFTER_PRINT_TRIES {
            let saved = match self.shoot(req).await {
                Ok(jpeg) => self
                    .log
                    .save_after_print_photo(req, &jpeg)
                    .await
                    .map_err(|e| e.to_string()),
                Err(e) => Err(e),
            };
            match saved {
                Ok(()) => return,
                Err(e) if attempt == AFTER_PRINT_TRIES => {
                    warn!(request = %req.id, "no photo after the print: {e}")
                }
                Err(_) => tokio::time::sleep(AFTER_PRINT_RETRY).await,
            }
        }
    }

    async fn shoot(&self, req: &PrintRequest) -> Result<Vec<u8>, String> {
        let device = self
            .devices
            .get(&req.device_id)
            .ok_or("the printer is not configured")?;
        let jpeg = device.snapshot().await.map_err(|e| e.to_string())?;
        Ok(jpeg.to_vec())
    }
}
