//! A device that is not reachable yet. The server must start without its printers being on, so an
//! unreachable device is registered as `Offline` and connected in the background.

use crate::util::{AbortOnDrop, lock};
use crate::{DeviceDriver, DeviceError, PrinterDevice, Result, StartOptions, TimeLapse};
use async_trait::async_trait;
use bytes::Bytes;
use physical_types::DeviceId;
use physical_types::device::{DeviceInfo, DeviceKind, DeviceStatus, PrinterProfile};
use std::sync::{Arc, Mutex, OnceLock};
use std::time::Duration;
use tokio::sync::broadcast::{self, error::RecvError};

/// How often an offline device is retried.
pub const DEFAULT_RETRY_INTERVAL: Duration = Duration::from_secs(15);

struct Shared {
    placeholder_info: DeviceInfo,
    placeholder_profile: PrinterProfile,
    inner: OnceLock<Arc<dyn PrinterDevice>>,
    last_error: Mutex<String>,
    tx: broadcast::Sender<DeviceStatus>,
}

/// Wraps a driver connection that is retried every `interval` until it succeeds, then forwards to the real
/// device. Until then it reports `Offline` and refuses commands with `Unreachable`.
///
/// While offline, `info().model` is the driver id and `profile()` is an empty placeholder (zero-size bed, no
/// materials), because nothing is known about the printer yet. After the connection succeeds both are the real
/// device's.
pub struct ReconnectingDevice {
    shared: Arc<Shared>,
    _task: AbortOnDrop,
}

impl ReconnectingDevice {
    /// `first_error` is why the first attempt failed; it is shown as the offline status message.
    pub fn new(
        driver: Arc<dyn DeviceDriver>,
        id: DeviceId,
        name: String,
        config: serde_json::Value,
        first_error: &DeviceError,
        interval: Duration,
    ) -> Arc<Self> {
        let (tx, _) = broadcast::channel(64);
        let shared = Arc::new(Shared {
            placeholder_info: DeviceInfo {
                id: id.clone(),
                kind: DeviceKind::Printer,
                driver: driver.id().to_string(),
                name: name.clone(),
                model: driver.id().to_string(),
            },
            placeholder_profile: driver.static_profile().unwrap_or_else(|| PrinterProfile {
                bed_mm: [0.0; 3],
                bed_origin: [0.0; 2],
                nozzle_mm: 0.0,
                preset_family: driver.id().to_string(),
                materials: Vec::new(),
                time_lapse: false,
            }),
            inner: OnceLock::new(),
            last_error: Mutex::new(first_error.to_string()),
            tx,
        });
        let task = tokio::spawn(reconnect_loop(
            shared.clone(),
            driver,
            id,
            name,
            config,
            interval,
        ));
        Arc::new(Self {
            shared,
            _task: AbortOnDrop(task),
        })
    }

    /// Whether the real device is connected yet.
    pub fn is_connected(&self) -> bool {
        self.shared.inner.get().is_some()
    }

    fn inner(&self) -> Result<&Arc<dyn PrinterDevice>> {
        self.shared.inner.get().ok_or_else(|| {
            DeviceError::Unreachable(format!(
                "device is offline, reconnecting ({})",
                lock(&self.shared.last_error)
            ))
        })
    }
}

async fn reconnect_loop(
    shared: Arc<Shared>,
    driver: Arc<dyn DeviceDriver>,
    id: DeviceId,
    name: String,
    config: serde_json::Value,
    interval: Duration,
) {
    let device = loop {
        tokio::time::sleep(interval).await;
        match driver
            .connect(id.clone(), name.clone(), config.clone())
            .await
        {
            Ok(device) => break device,
            Err(e) => {
                tracing::debug!(device = %id, error = %e, "device still unreachable");
                *lock(&shared.last_error) = e.to_string();
            }
        }
    };
    tracing::info!(device = %id, "device connected after being offline");
    // Subscribe before publishing so no update between the two is lost.
    let mut updates = device.subscribe();
    let _ = shared.inner.set(device.clone());
    if let Ok(status) = device.status().await {
        let _ = shared.tx.send(status);
    }
    // From here this task only relays the real device's updates.
    loop {
        match updates.recv().await {
            Ok(status) => {
                let _ = shared.tx.send(status);
            }
            Err(RecvError::Lagged(_)) => continue,
            Err(RecvError::Closed) => return,
        }
    }
}

#[async_trait]
impl PrinterDevice for ReconnectingDevice {
    fn info(&self) -> &DeviceInfo {
        self.shared
            .inner
            .get()
            .map_or(&self.shared.placeholder_info, |d| d.info())
    }

    fn profile(&self) -> &PrinterProfile {
        self.shared
            .inner
            .get()
            .map_or(&self.shared.placeholder_profile, |d| d.profile())
    }

    async fn status(&self) -> Result<DeviceStatus> {
        match self.shared.inner.get() {
            Some(device) => device.status().await,
            None => {
                let mut status = DeviceStatus::offline(self.shared.placeholder_info.id.clone());
                status.message = Some(lock(&self.shared.last_error).clone());
                Ok(status)
            }
        }
    }

    fn subscribe(&self) -> broadcast::Receiver<DeviceStatus> {
        self.shared.tx.subscribe()
    }

    async fn upload(&self, file_name: &str, data: Bytes) -> Result<()> {
        self.inner()?.upload(file_name, data).await
    }

    async fn start(&self, file_name: &str, opts: StartOptions) -> Result<()> {
        self.inner()?.start(file_name, opts).await
    }

    async fn pause(&self) -> Result<()> {
        self.inner()?.pause().await
    }

    async fn resume(&self) -> Result<()> {
        self.inner()?.resume().await
    }

    async fn stop(&self) -> Result<()> {
        self.inner()?.stop().await
    }

    async fn snapshot(&self) -> Result<Bytes> {
        self.inner()?.snapshot().await
    }

    async fn time_lapse(&self, file_name: &str) -> Result<TimeLapse> {
        self.inner()?.time_lapse(file_name).await
    }
}
