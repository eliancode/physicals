//! In-memory implementations of every service trait `AppState` needs. They back this crate's tests and
//! `physical-server run --demo`; they are simple on purpose and make no durability promises.

use async_trait::async_trait;
use bytes::Bytes;
use physical_device::{DeviceLookup, PrinterDevice, StartOptions};
use physical_printing::{NewPrintRequest, PrintError, PrintService};
use physical_store::{BlobStore, EventStore, StoreError};
use physical_types::api::v1::{AddSpool, QueueView};
use physical_types::device::{DeviceInfo, DeviceKind, DeviceStatus, PrinterProfile, PrinterState};
use physical_types::event::{Actor, Event, StoredEvent};
use physical_types::filament::{Spool, SpoolHistory};
use physical_types::printing::{PrintRequest, PrintRequestState, PrintSummary, ScheduledStart};
use physical_types::*;
use sha2::{Digest, Sha256};
use std::collections::{BTreeMap, HashMap};
use std::path::PathBuf;
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::{Arc, Mutex};
use tokio::sync::broadcast;

fn lock<T>(m: &Mutex<T>) -> std::sync::MutexGuard<'_, T> {
    m.lock().unwrap_or_else(|p| p.into_inner())
}

// ---- events ---------------------------------------------------------------------------------------------------

pub struct FakeEventStore {
    rows: Mutex<Vec<StoredEvent>>,
    tx: broadcast::Sender<StoredEvent>,
}

impl Default for FakeEventStore {
    fn default() -> Self {
        Self::with_capacity(1024)
    }
}

impl FakeEventStore {
    /// `capacity` is the live feed's buffer: a small one makes slow subscribers lag.
    pub fn with_capacity(capacity: usize) -> Self {
        Self {
            rows: Mutex::new(Vec::new()),
            tx: broadcast::channel(capacity).0,
        }
    }

    fn push(&self, stream: &StreamId, event: Event, broadcast: bool) -> StoredEvent {
        let mut rows = lock(&self.rows);
        let row = StoredEvent {
            seq: rows.len() as i64 + 1,
            ts: Ts::now(),
            stream: stream.clone(),
            event,
        };
        rows.push(row.clone());
        if broadcast {
            let _ = self.tx.send(row.clone());
        }
        row
    }

    /// Append without telling live subscribers (to test that the stream fills a hole from the log).
    pub fn append_unbroadcast(&self, stream: &StreamId, event: Event) -> StoredEvent {
        self.push(stream, event, false)
    }
}

#[async_trait]
impl EventStore for FakeEventStore {
    async fn append(
        &self,
        stream: &StreamId,
        events: Vec<Event>,
    ) -> physical_store::Result<Vec<StoredEvent>> {
        Ok(events
            .into_iter()
            .map(|e| self.push(stream, e, true))
            .collect())
    }
    async fn read_stream(
        &self,
        stream: &StreamId,
        after_seq: i64,
    ) -> physical_store::Result<Vec<StoredEvent>> {
        Ok(lock(&self.rows)
            .iter()
            .filter(|r| r.seq > after_seq && &r.stream == stream)
            .cloned()
            .collect())
    }
    async fn read_all(
        &self,
        after_seq: i64,
        limit: usize,
    ) -> physical_store::Result<Vec<StoredEvent>> {
        Ok(lock(&self.rows)
            .iter()
            .filter(|r| r.seq > after_seq)
            .take(limit)
            .cloned()
            .collect())
    }
    async fn head_seq(&self) -> physical_store::Result<i64> {
        Ok(lock(&self.rows).len() as i64)
    }
    fn subscribe(&self) -> broadcast::Receiver<StoredEvent> {
        self.tx.subscribe()
    }
}

// ---- blobs ----------------------------------------------------------------------------------------------------

#[derive(Default)]
pub struct FakeBlobStore {
    blobs: Mutex<HashMap<String, Bytes>>,
}

#[async_trait]
impl BlobStore for FakeBlobStore {
    async fn put(
        &self,
        data: Bytes,
        name: Option<String>,
        media_type: Option<String>,
    ) -> physical_store::Result<BlobRef> {
        let sha256 = hex::encode(Sha256::digest(&data));
        let size = data.len() as u64;
        lock(&self.blobs).insert(sha256.clone(), data);
        Ok(BlobRef {
            sha256,
            size,
            name,
            media_type,
        })
    }
    async fn get(&self, sha256: &str) -> physical_store::Result<Bytes> {
        lock(&self.blobs)
            .get(sha256)
            .cloned()
            .ok_or_else(|| StoreError::NotFound(format!("blob {sha256}")))
    }
    async fn exists(&self, sha256: &str) -> physical_store::Result<bool> {
        Ok(lock(&self.blobs).contains_key(sha256))
    }
    async fn local_path(&self, sha256: &str) -> physical_store::Result<PathBuf> {
        Err(StoreError::Other(format!(
            "the in-memory blob store has no file for {sha256}"
        )))
    }
}

// ---- devices --------------------------------------------------------------------------------------------------

pub struct FakePrinter {
    info: DeviceInfo,
    profile: PrinterProfile,
    status: Mutex<DeviceStatus>,
    tx: broadcast::Sender<DeviceStatus>,
    camera: Mutex<Option<Bytes>>,
}

impl FakePrinter {
    pub fn new(id: &str, name: &str) -> Arc<Self> {
        let id = DeviceId::from(id);
        let mut status = DeviceStatus::offline(id.clone());
        status.state = PrinterState::Idle;
        Arc::new(Self {
            info: DeviceInfo {
                id,
                kind: DeviceKind::Printer,
                driver: "fake".into(),
                name: name.into(),
                model: "Fake Printer".into(),
            },
            profile: PrinterProfile {
                bed_mm: [256.0, 256.0, 256.0],
                bed_origin: [0.0, 0.0],
                nozzle_mm: 0.4,
                preset_family: "fake".into(),
                materials: vec!["PLA".into(), "PETG".into()],
                time_lapse: false,
            },
            status: Mutex::new(status),
            tx: broadcast::channel(64).0,
            camera: Mutex::new(None),
        })
    }

    /// What the camera sees. `None`, as it starts: no camera.
    pub fn set_camera(&self, jpeg: Option<Bytes>) {
        *lock(&self.camera) = jpeg;
    }

    /// Change the state and push it to live subscribers.
    pub fn set_state(&self, state: PrinterState, progress: Option<f32>) {
        let mut st = lock(&self.status);
        st.state = state;
        st.progress = progress;
        st.ts = Ts::now();
        let _ = self.tx.send(st.clone());
    }
}

#[async_trait]
impl PrinterDevice for FakePrinter {
    fn info(&self) -> &DeviceInfo {
        &self.info
    }
    fn profile(&self) -> &PrinterProfile {
        &self.profile
    }
    async fn status(&self) -> physical_device::Result<DeviceStatus> {
        Ok(lock(&self.status).clone())
    }
    fn subscribe(&self) -> broadcast::Receiver<DeviceStatus> {
        self.tx.subscribe()
    }
    async fn upload(&self, _file_name: &str, _data: Bytes) -> physical_device::Result<()> {
        Ok(())
    }
    async fn start(&self, _file_name: &str, _opts: StartOptions) -> physical_device::Result<()> {
        Ok(())
    }
    async fn pause(&self) -> physical_device::Result<()> {
        Ok(())
    }
    async fn resume(&self) -> physical_device::Result<()> {
        Ok(())
    }
    async fn stop(&self) -> physical_device::Result<()> {
        Ok(())
    }
    async fn snapshot(&self) -> physical_device::Result<Bytes> {
        lock(&self.camera)
            .clone()
            .ok_or_else(|| physical_device::DeviceError::Unsupported("no camera".into()))
    }
}

#[derive(Default)]
pub struct FakeDevices {
    devices: Vec<Arc<dyn PrinterDevice>>,
}

impl FakeDevices {
    pub fn new(devices: Vec<Arc<dyn PrinterDevice>>) -> Self {
        Self { devices }
    }
}

impl DeviceLookup for FakeDevices {
    fn get(&self, id: &DeviceId) -> Option<Arc<dyn PrinterDevice>> {
        self.devices.iter().find(|d| &d.info().id == id).cloned()
    }
    fn list(&self) -> Vec<Arc<dyn PrinterDevice>> {
        self.devices.clone()
    }
}

// ---- printing -------------------------------------------------------------------------------------------------

#[derive(Default)]
struct PrintInner {
    requests: BTreeMap<PrintRequestId, PrintRequest>,
    /// The queue, first to print first.
    order: Vec<PrintRequestId>,
    spools: Vec<Spool>,
}

/// Follows the state machine in `physical_types::printing` and the start rules in `physical_printing`.
#[derive(Default)]
pub struct FakePrinting {
    inner: Mutex<PrintInner>,
    start_calls: AtomicUsize,
    last_start: Mutex<Option<(DeviceId, bool, bool, bool)>>,
}

impl FakePrinting {
    /// How many times `start_next` was reached. Tests assert this stays 0 where no print may start.
    pub fn start_calls(&self) -> usize {
        self.start_calls.load(Ordering::SeqCst)
    }
    /// The arguments of the last `start_next` call: device, bed_clear, filament_loaded, level_bed.
    pub fn last_start(&self) -> Option<(DeviceId, bool, bool, bool)> {
        lock(&self.last_start).clone()
    }

    /// Put a request into the fake's queue, as an agent's `file_request` would.
    pub fn seed_request(&self, device_id: &DeviceId, title: &str, gcode: BlobRef) -> PrintRequest {
        let now = Ts::now();
        let req = PrintRequest {
            id: PrintRequestId::new(),
            device_id: device_id.clone(),
            title: title.into(),
            file_name: None,
            note: "seeded by the in-memory fake".into(),
            model: None,
            gcode,
            summary: PrintSummary {
                weight_g: 12.5,
                time_s: 1800,
                layers: 120,
                material: "PLA".into(),
                nozzle_c: 210.0,
                bed_c: 60.0,
                preset_family: "fake".into(),
                settings: BTreeMap::new(),
                size_mm: None,
            },
            spool_id: None,
            time_lapse: false,
            state: PrintRequestState::Queued,
            created: now,
            updated: now,
            reason: None,
        };
        let mut inner = lock(&self.inner);
        inner.requests.insert(req.id.clone(), req.clone());
        inner.order.push(req.id.clone());
        req
    }

    fn mv(
        inner: &mut PrintInner,
        id: &PrintRequestId,
        to: PrintRequestState,
        reason: Option<String>,
    ) -> physical_printing::Result<PrintRequest> {
        let req = inner
            .requests
            .get_mut(id)
            .ok_or_else(|| PrintError::NotFound(format!("print request {id}")))?;
        if !req.state.can_become(to) {
            return Err(PrintError::Refused(format!(
                "a request that is {:?} cannot become {:?}",
                req.state, to
            )));
        }
        req.state = to;
        req.updated = Ts::now();
        req.reason = reason;
        let out = req.clone();
        inner.order.retain(|o| o != id);
        if to == PrintRequestState::Queued {
            inner.order.push(id.clone());
        }
        Ok(out)
    }
}

#[async_trait]
impl PrintService for FakePrinting {
    async fn file_request(&self, new: NewPrintRequest) -> physical_printing::Result<PrintRequest> {
        Ok(self.seed_request(&new.device_id, &new.title, new.gcode))
    }
    async fn get(&self, id: &PrintRequestId) -> physical_printing::Result<PrintRequest> {
        lock(&self.inner)
            .requests
            .get(id)
            .cloned()
            .ok_or_else(|| PrintError::NotFound(format!("print request {id}")))
    }
    async fn request_of_file(
        &self,
        device_id: &DeviceId,
        file: &str,
    ) -> physical_printing::Result<Option<PrintRequest>> {
        Ok(lock(&self.inner)
            .requests
            .values()
            .find(|r| &r.device_id == device_id && r.printer_file() == file)
            .cloned())
    }
    async fn queue(&self) -> physical_printing::Result<QueueView> {
        let inner = lock(&self.inner);
        Ok(QueueView {
            queue: inner
                .order
                .iter()
                .filter_map(|id| inner.requests.get(id).cloned())
                .collect(),
            active: inner
                .requests
                .values()
                .filter(|r| {
                    matches!(
                        r.state,
                        PrintRequestState::Armed | PrintRequestState::Running
                    )
                })
                .cloned()
                .collect(),
            scheduled: vec![],
            on_printer: vec![],
        })
    }
    async fn cancel(
        &self,
        id: &PrintRequestId,
        _by: Actor,
    ) -> physical_printing::Result<PrintRequest> {
        Self::mv(
            &mut lock(&self.inner),
            id,
            PrintRequestState::Cancelled,
            None,
        )
    }
    async fn reorder(&self, order: Vec<PrintRequestId>) -> physical_printing::Result<()> {
        let mut inner = lock(&self.inner);
        let mut a = order.clone();
        let mut b = inner.order.clone();
        a.sort();
        b.sort();
        if a != b {
            return Err(PrintError::Refused(
                "the new order must list exactly the queued requests".into(),
            ));
        }
        inner.order = order;
        Ok(())
    }
    async fn remove_from_queue(
        &self,
        id: &PrintRequestId,
        by: Actor,
    ) -> physical_printing::Result<PrintRequest> {
        if !lock(&self.inner).order.contains(id) {
            return Err(PrintError::Refused("not waiting in the queue".into()));
        }
        self.cancel(id, by).await
    }
    async fn start_next(
        &self,
        device_id: &DeviceId,
        bed_clear: bool,
        filament_loaded: bool,
        level_bed: bool,
    ) -> physical_printing::Result<PrintRequest> {
        self.start_calls.fetch_add(1, Ordering::SeqCst);
        *lock(&self.last_start) = Some((device_id.clone(), bed_clear, filament_loaded, level_bed));
        if !(bed_clear && filament_loaded) {
            return Err(PrintError::Refused(
                "a person must confirm the bed is clear and the filament is loaded".into(),
            ));
        }
        let mut inner = lock(&self.inner);
        let next = inner
            .order
            .iter()
            .find(|id| {
                inner
                    .requests
                    .get(*id)
                    .is_some_and(|r| &r.device_id == device_id)
            })
            .cloned()
            .ok_or_else(|| PrintError::Refused("nothing is queued for this printer".into()))?;
        Self::mv(&mut inner, &next, PrintRequestState::Armed, None)?;
        Self::mv(&mut inner, &next, PrintRequestState::Running, None)
    }
    async fn start_request(
        &self,
        id: &PrintRequestId,
        bed_clear: bool,
        filament_loaded: bool,
        _level_bed: bool,
    ) -> physical_printing::Result<PrintRequest> {
        if !(bed_clear && filament_loaded) {
            return Err(PrintError::Refused("the person has not confirmed".into()));
        }
        let mut inner = lock(&self.inner);
        Self::mv(&mut inner, id, PrintRequestState::Armed, None)?;
        Self::mv(&mut inner, id, PrintRequestState::Running, None)
    }
    async fn schedule_start(
        &self,
        _id: &PrintRequestId,
        _at: Ts,
        _bed_clear: bool,
        _filament_loaded: bool,
        _level_bed: bool,
    ) -> physical_printing::Result<ScheduledStart> {
        Err(PrintError::Refused("the fake does not schedule".into()))
    }
    async fn unschedule_start(
        &self,
        _device_id: &DeviceId,
        _reason: &str,
    ) -> physical_printing::Result<Option<ScheduledStart>> {
        Ok(None)
    }
    fn bed_uses(&self, _device_id: &DeviceId) -> u64 {
        0
    }
    async fn spools(&self) -> physical_printing::Result<Vec<Spool>> {
        Ok(lock(&self.inner).spools.clone())
    }
    async fn add_spool(&self, new: AddSpool) -> physical_printing::Result<Spool> {
        let spool = Spool {
            id: SpoolId::new(),
            material: new.material,
            color: new.color,
            brand: new.brand,
            diameter_mm: new.diameter_mm.unwrap_or(1.75),
            initial_g: new.initial_g,
            remaining_g: new.initial_g,
            loaded_in: None,
        };
        lock(&self.inner).spools.push(spool.clone());
        Ok(spool)
    }
    async fn load_spool(
        &self,
        spool_id: &SpoolId,
        device_id: Option<DeviceId>,
    ) -> physical_printing::Result<()> {
        let mut inner = lock(&self.inner);
        if !inner.spools.iter().any(|s| &s.id == spool_id) {
            return Err(PrintError::NotFound(format!("spool {spool_id}")));
        }
        if let Some(d) = &device_id {
            for s in inner
                .spools
                .iter_mut()
                .filter(|s| s.loaded_in.as_ref() == Some(d))
            {
                s.loaded_in = None;
            }
        }
        let spool = inner
            .spools
            .iter_mut()
            .find(|s| &s.id == spool_id)
            .expect("spool existence checked above");
        spool.loaded_in = device_id;
        Ok(())
    }
    async fn set_spool_weight(
        &self,
        id: &SpoolId,
        remaining_g: f32,
        _note: Option<String>,
        _by: Actor,
    ) -> physical_printing::Result<Spool> {
        let mut inner = lock(&self.inner);
        let spools = &mut inner.spools;
        let spool = spools
            .iter_mut()
            .find(|s| &s.id == id)
            .ok_or_else(|| PrintError::NotFound(format!("spool {id}")))?;
        if !(0.0..=spool.initial_g).contains(&remaining_g) {
            return Err(PrintError::Refused("more than was on it when new".into()));
        }
        spool.remaining_g = remaining_g;
        Ok(spool.clone())
    }
    async fn spool_history(&self, id: &SpoolId) -> physical_printing::Result<SpoolHistory> {
        let spools = self.spools().await?;
        let spool = spools
            .into_iter()
            .find(|s| &s.id == id)
            .ok_or_else(|| PrintError::NotFound(format!("spool {id}")))?;
        Ok(SpoolHistory {
            recalculated_g: spool.remaining_g,
            spool,
            entries: Vec::new(),
            unknown_prints: 0,
        })
    }
    async fn remove_spool(&self, spool_id: &SpoolId) -> physical_printing::Result<()> {
        let mut inner = lock(&self.inner);
        let before = inner.spools.len();
        inner.spools.retain(|s| &s.id != spool_id);
        if inner.spools.len() == before {
            return Err(PrintError::NotFound(format!("spool {spool_id}")));
        }
        Ok(())
    }
}

// ---- all together ---------------------------------------------------------------------------------------------

/// The fakes behind an `AppState`, kept as concrete types so tests and the demo can poke at them.
pub struct Fakes {
    pub events: Arc<FakeEventStore>,
    pub blobs: Arc<FakeBlobStore>,
    pub printer: Arc<FakePrinter>,
    pub printing: Arc<FakePrinting>,
}

impl Fakes {
    /// One printer (`printer1`) and an empty queue.
    pub fn new(events: FakeEventStore) -> Self {
        Self {
            events: Arc::new(events),
            blobs: Arc::new(FakeBlobStore::default()),
            printer: FakePrinter::new("printer1", "Demo printer"),
            printing: Arc::new(FakePrinting::default()),
        }
    }

    pub fn state(&self, data_dir: PathBuf, version: &str) -> crate::AppState {
        crate::AppState::new(
            self.events.clone(),
            self.blobs.clone(),
            Arc::new(FakeDevices::new(vec![self.printer.clone()])),
            self.printing.clone(),
            data_dir,
            version,
        )
    }
}
