//! Test doubles that depend only on the traits of `physical-store` and `physical-device`, plus a rig that wires a
//! `PrintManager` to them.

use crate::{GcodeAnalyzer, NewPrintRequest, PrintConfig, PrintManager, PrintService};
use async_trait::async_trait;
use bytes::Bytes;
use physical_device::{DeviceError, DeviceLookup, PrinterDevice, StartOptions};
use physical_gcode::{Check, GcodeReport};
use physical_store::{BlobStore, EventStore, StoreError};
use physical_types::api::v1::AddSpool;
use physical_types::device::{DeviceInfo, DeviceKind, DeviceStatus, PrinterProfile, PrinterState};
use physical_types::event::{Event, StoredEvent};
use physical_types::filament::Spool;
use physical_types::printing::PrintRequest;
use physical_types::*;
use sha2::{Digest, Sha256};
use std::collections::HashMap;
use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};
use std::sync::{Arc, Mutex};
use std::time::Duration;
use tokio::sync::{Notify, broadcast};

/// An in-memory event log. Events go through the same `type` + `v` + JSON encoding a real store uses.
pub struct MemStore {
    rows: Mutex<Vec<StoredEvent>>,
    tx: broadcast::Sender<StoredEvent>,
}

impl MemStore {
    pub fn new() -> Arc<Self> {
        Arc::new(Self {
            rows: Mutex::new(Vec::new()),
            tx: broadcast::channel(256).0,
        })
    }
    pub fn events(&self) -> Vec<Event> {
        self.rows
            .lock()
            .unwrap()
            .iter()
            .map(|r| r.event.clone())
            .collect()
    }
}

#[async_trait]
impl EventStore for MemStore {
    async fn append(
        &self,
        stream: &StreamId,
        events: Vec<Event>,
    ) -> physical_store::Result<Vec<StoredEvent>> {
        let mut rows = self.rows.lock().unwrap();
        let mut out = Vec::new();
        for e in events {
            let event = Event::decode(&e.type_name(), e.version(), e.to_json());
            let row = StoredEvent {
                seq: rows.len() as i64 + 1,
                ts: Ts::now(),
                stream: stream.clone(),
                event,
            };
            rows.push(row.clone());
            let _ = self.tx.send(row.clone());
            out.push(row);
        }
        Ok(out)
    }
    async fn read_stream(
        &self,
        stream: &StreamId,
        after_seq: i64,
    ) -> physical_store::Result<Vec<StoredEvent>> {
        Ok(self
            .rows
            .lock()
            .unwrap()
            .iter()
            .filter(|r| &r.stream == stream && r.seq > after_seq)
            .cloned()
            .collect())
    }
    async fn read_all(
        &self,
        after_seq: i64,
        limit: usize,
    ) -> physical_store::Result<Vec<StoredEvent>> {
        Ok(self
            .rows
            .lock()
            .unwrap()
            .iter()
            .filter(|r| r.seq > after_seq)
            .take(limit)
            .cloned()
            .collect())
    }
    async fn head_seq(&self) -> physical_store::Result<i64> {
        Ok(self.rows.lock().unwrap().len() as i64)
    }
    fn subscribe(&self) -> broadcast::Receiver<StoredEvent> {
        self.tx.subscribe()
    }
}

#[derive(Default)]
pub struct MemBlobs {
    files: Mutex<HashMap<String, Bytes>>,
}

impl MemBlobs {
    pub fn new() -> Arc<Self> {
        Arc::new(Self::default())
    }
    /// Change what is stored under a hash, as a damaged disk would.
    pub fn tamper(&self, sha256: &str, data: &'static [u8]) {
        self.files
            .lock()
            .unwrap()
            .insert(sha256.to_string(), Bytes::from_static(data));
    }
}

#[async_trait]
impl BlobStore for MemBlobs {
    async fn put(
        &self,
        data: Bytes,
        name: Option<String>,
        media_type: Option<String>,
    ) -> physical_store::Result<BlobRef> {
        let sha256 = hex::encode(Sha256::digest(&data));
        let size = data.len() as u64;
        self.files.lock().unwrap().insert(sha256.clone(), data);
        Ok(BlobRef {
            sha256,
            size,
            name,
            media_type,
        })
    }
    async fn get(&self, sha256: &str) -> physical_store::Result<Bytes> {
        self.files
            .lock()
            .unwrap()
            .get(sha256)
            .cloned()
            .ok_or_else(|| StoreError::NotFound(format!("blob {sha256}")))
    }
    async fn exists(&self, sha256: &str) -> physical_store::Result<bool> {
        Ok(self.files.lock().unwrap().contains_key(sha256))
    }
    async fn local_path(&self, sha256: &str) -> physical_store::Result<std::path::PathBuf> {
        Err(StoreError::NotFound(sha256.to_string()))
    }
}

pub fn profile() -> PrinterProfile {
    PrinterProfile {
        bed_mm: [256.0, 256.0, 256.0],
        bed_origin: [0.0, 0.0],
        nozzle_mm: 0.4,
        preset_family: "elegoo-cc2".into(),
        materials: vec!["PLA".into(), "PETG".into()],
        time_lapse: true,
    }
}

pub fn status(device_id: &DeviceId, state: PrinterState, progress: Option<f32>) -> DeviceStatus {
    let mut s = DeviceStatus::offline(device_id.clone());
    s.state = state;
    s.progress = progress;
    s
}

pub struct FakePrinter {
    info: DeviceInfo,
    profile: PrinterProfile,
    current: Mutex<DeviceStatus>,
    tx: broadcast::Sender<DeviceStatus>,
    pub fail_upload: AtomicBool,
    pub fail_start: AtomicBool,
    /// The start command gets no answer, as when the connection drops.
    pub lose_start: AtomicBool,
    pub fail_stop: AtomicBool,
    pub uploads: Mutex<Vec<(String, usize)>>,
    pub starts: Mutex<Vec<(String, bool)>>,
    /// For each start, whether it asked for a time-lapse.
    pub time_lapse_starts: Mutex<Vec<bool>>,
    pub stops: AtomicUsize,
    /// While set, `upload` waits for `release_upload`.
    pub hold_upload: AtomicBool,
    pub upload_entered: Notify,
    pub release_upload: Notify,
}

impl FakePrinter {
    pub fn new(name: &str) -> Arc<Self> {
        let id = DeviceId::new();
        Arc::new(Self {
            info: DeviceInfo {
                id: id.clone(),
                kind: DeviceKind::Printer,
                driver: "fake".into(),
                name: name.into(),
                model: "Fake".into(),
            },
            profile: profile(),
            current: Mutex::new(status(&id, PrinterState::Idle, None)),
            tx: broadcast::channel(64).0,
            fail_upload: AtomicBool::new(false),
            fail_start: AtomicBool::new(false),
            lose_start: AtomicBool::new(false),
            fail_stop: AtomicBool::new(false),
            uploads: Mutex::new(Vec::new()),
            starts: Mutex::new(Vec::new()),
            time_lapse_starts: Mutex::default(),
            stops: AtomicUsize::new(0),
            hold_upload: AtomicBool::new(false),
            upload_entered: Notify::new(),
            release_upload: Notify::new(),
        })
    }
    pub fn id(&self) -> DeviceId {
        self.info.id.clone()
    }
    /// Change what the printer reports and push it on the live feed.
    pub fn set(&self, state: PrinterState, progress: Option<f32>) -> DeviceStatus {
        let s = status(&self.info.id, state, progress);
        *self.current.lock().unwrap() = s.clone();
        let _ = self.tx.send(s.clone());
        s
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
        Ok(self.current.lock().unwrap().clone())
    }
    fn subscribe(&self) -> broadcast::Receiver<DeviceStatus> {
        self.tx.subscribe()
    }
    async fn upload(&self, file_name: &str, data: Bytes) -> physical_device::Result<()> {
        self.upload_entered.notify_one();
        if self.hold_upload.load(Ordering::SeqCst) {
            self.release_upload.notified().await;
        }
        if self.fail_upload.load(Ordering::SeqCst) {
            return Err(DeviceError::Unreachable("connection reset".into()));
        }
        self.uploads
            .lock()
            .unwrap()
            .push((file_name.to_string(), data.len()));
        Ok(())
    }
    async fn start(&self, file_name: &str, opts: StartOptions) -> physical_device::Result<()> {
        if self.fail_start.load(Ordering::SeqCst) {
            return Err(DeviceError::Refused("door open".into()));
        }
        if self.lose_start.load(Ordering::SeqCst) {
            return Err(DeviceError::Unreachable("no answer".into()));
        }
        self.starts
            .lock()
            .unwrap()
            .push((file_name.to_string(), opts.level_bed));
        self.time_lapse_starts.lock().unwrap().push(opts.time_lapse);
        Ok(())
    }
    async fn pause(&self) -> physical_device::Result<()> {
        Ok(())
    }
    async fn resume(&self) -> physical_device::Result<()> {
        Ok(())
    }
    async fn stop(&self) -> physical_device::Result<()> {
        if self.fail_stop.load(Ordering::SeqCst) {
            return Err(DeviceError::Unreachable("no route".into()));
        }
        self.stops.fetch_add(1, Ordering::SeqCst);
        Ok(())
    }
}

#[derive(Default)]
pub struct FakeDevices(Mutex<Vec<Arc<dyn PrinterDevice>>>);

impl FakeDevices {
    pub fn add(&self, d: Arc<dyn PrinterDevice>) {
        self.0.lock().unwrap().push(d);
    }
}

impl DeviceLookup for FakeDevices {
    fn get(&self, id: &DeviceId) -> Option<Arc<dyn PrinterDevice>> {
        self.0
            .lock()
            .unwrap()
            .iter()
            .find(|d| &d.info().id == id)
            .cloned()
    }
    fn list(&self) -> Vec<Arc<dyn PrinterDevice>> {
        self.0.lock().unwrap().clone()
    }
}

pub fn good_report() -> GcodeReport {
    GcodeReport {
        layers: 120,
        time_s: 5400,
        filament_mm: 14_000.0,
        filament_g: 42.5,
        max_nozzle_c: 220.0,
        max_bed_c: 60.0,
        bounds_mm: [10.0, 10.0, 0.2, 90.0, 90.0, 24.0],
        checks: vec![Check {
            name: "homes_first".into(),
            ok: true,
            detail: "G28 before the first move".into(),
        }],
        material: "PLA".into(),
        layer_height_mm: 0.2,
        first_layer_z_mm: 0.2,
        extruded_mm: 14_000.0,
        time_estimated: false,
        slicer_filament_g: None,
    }
}

/// An analyzer that returns whatever report a test sets, and counts its calls.
pub struct ScriptedAnalyzer {
    pub report: Mutex<GcodeReport>,
    pub calls: AtomicUsize,
}

impl GcodeAnalyzer for ScriptedAnalyzer {
    fn analyze(&self, _: &str, _: &PrinterProfile, _: &str) -> GcodeReport {
        self.calls.fetch_add(1, Ordering::SeqCst);
        self.report.lock().unwrap().clone()
    }
}

pub struct Rig {
    pub store: Arc<MemStore>,
    pub blobs: Arc<MemBlobs>,
    pub devices: Arc<FakeDevices>,
    pub printers: Vec<Arc<FakePrinter>>,
    pub analyzer: Arc<ScriptedAnalyzer>,
    pub mgr: Arc<PrintManager>,
    pub config: PrintConfig,
    next_file: AtomicUsize,
}

/// Timings that make a test deterministic: a finished printer is believed at once.
pub fn test_config() -> PrintConfig {
    PrintConfig {
        start_grace: Duration::ZERO,
        poll_interval: Duration::from_millis(20),
        rescan_interval: Duration::from_millis(20),
        ..PrintConfig::default()
    }
}

impl Rig {
    pub async fn new() -> Self {
        Self::with(test_config(), 1).await
    }

    pub async fn with(config: PrintConfig, printers: usize) -> Self {
        let store = MemStore::new();
        let blobs = MemBlobs::new();
        let devices = Arc::new(FakeDevices::default());
        let printers: Vec<_> = (0..printers)
            .map(|i| FakePrinter::new(&format!("printer {i}")))
            .collect();
        for p in &printers {
            devices.add(p.clone());
        }
        let analyzer = Arc::new(ScriptedAnalyzer {
            report: Mutex::new(good_report()),
            calls: AtomicUsize::new(0),
        });
        let mgr = PrintManager::open_with(
            store.clone(),
            blobs.clone(),
            devices.clone(),
            analyzer.clone(),
            config.clone(),
        )
        .await
        .unwrap();
        Self {
            store,
            blobs,
            devices,
            printers,
            analyzer,
            mgr,
            config,
            next_file: AtomicUsize::new(0),
        }
    }

    /// A new manager over the same log, as after a restart.
    pub async fn reopen(&self) -> Arc<PrintManager> {
        PrintManager::open_with(
            self.store.clone(),
            self.blobs.clone(),
            self.devices.clone(),
            self.analyzer.clone(),
            self.config.clone(),
        )
        .await
        .unwrap()
    }

    pub fn printer(&self) -> &Arc<FakePrinter> {
        &self.printers[0]
    }

    /// Store a distinct G-code file.
    pub async fn gcode(&self) -> BlobRef {
        let n = self.next_file.fetch_add(1, Ordering::SeqCst);
        self.blobs
            .put(
                Bytes::from(format!("G28\nG1 X10 Y10 E1 ; file {n}\n")),
                Some(format!("part{n}.gcode")),
                None,
            )
            .await
            .unwrap()
    }

    pub async fn new_request_for(&self, printer: usize) -> NewPrintRequest {
        NewPrintRequest {
            device_id: self.printers[printer].id(),
            title: "Bracket".into(),
            file_name: "bracket".into(),
            note: "holds the thing".into(),
            model: None,
            gcode: self.gcode().await,
            material: "PLA".into(),
            preset_family: "elegoo-cc2".into(),
            settings: [("quality".to_string(), "standard".to_string())].into(),
            spool_id: None,
            time_lapse: false,
        }
    }

    pub async fn new_request(&self) -> NewPrintRequest {
        self.new_request_for(0).await
    }

    pub async fn file(&self) -> PrintRequest {
        let new = self.new_request().await;
        self.mgr.file_request(new).await.unwrap()
    }

    pub async fn spool(&self, material: &str, grams: f32) -> Spool {
        self.mgr
            .add_spool(AddSpool {
                material: material.into(),
                color: "grey".into(),
                brand: None,
                diameter_mm: None,
                initial_g: grams,
            })
            .await
            .unwrap()
    }

    /// File and start one request on the first printer; it is `Running` afterwards.
    pub async fn running(&self) -> PrintRequest {
        let r = self.file().await;
        let started = self
            .mgr
            .start_next(&self.printer().id(), true, true, false)
            .await
            .unwrap();
        assert_eq!(started.id, r.id);
        started
    }
}
