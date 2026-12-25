//! Test doubles for the traits other crates implement: in-memory event and blob stores, a fake print service,
//! a fake slicer and a fake printer. Test-only.

use crate::ToolContext;
use async_trait::async_trait;
use bytes::Bytes;
use physical_device::{DeviceLookup, PrinterDevice, StartOptions, TimeLapse};
use physical_printing::{NewPrintRequest, PrintError, PrintService};
use physical_sims::{Catalog, Receipt, RunManager, Store};
use physical_store::{BlobStore, StoreError};
use physical_types::api::v1::{AddSpool, QueueView};
use physical_types::device::{DeviceInfo, DeviceKind, DeviceStatus, PrinterProfile, PrinterState};
use physical_types::event::Actor;
use physical_types::filament::{Spool, SpoolHistory};
use physical_types::permissions::{AutoPermissions, PermissionMode};
use physical_types::printing::{PrintRequest, PrintRequestState, PrintSummary, ScheduledStart};
use physical_types::*;
use physical_workers::{PresetFamily, Quality, SliceRequest, SliceResult, Slicer, WorkerError};
use sha2::{Digest, Sha256};
use std::collections::HashMap;
use std::path::{Path, PathBuf};
use std::sync::{Arc, Mutex};
use tokio::sync::broadcast;

pub fn ctx_with(mode: PermissionMode, roots: Vec<PathBuf>) -> ToolContext {
    ToolContext {
        permissions: AutoPermissions {
            mode,
            extra: Default::default(),
        },
        roots,
    }
}

// ---- stores ----------------------------------------------------------------------------------------------

#[derive(Default)]
pub struct MemoryBlobs {
    blobs: Mutex<HashMap<String, Bytes>>,
}

#[async_trait]
impl BlobStore for MemoryBlobs {
    async fn put(
        &self,
        data: Bytes,
        name: Option<String>,
        media_type: Option<String>,
    ) -> physical_store::Result<BlobRef> {
        let sha256 = hex::encode(Sha256::digest(&data));
        let size = data.len() as u64;
        self.blobs.lock().unwrap().insert(sha256.clone(), data);
        Ok(BlobRef {
            sha256,
            size,
            name,
            media_type,
        })
    }
    async fn get(&self, sha256: &str) -> physical_store::Result<Bytes> {
        self.blobs
            .lock()
            .unwrap()
            .get(sha256)
            .cloned()
            .ok_or_else(|| StoreError::NotFound(sha256.to_string()))
    }
    async fn exists(&self, sha256: &str) -> physical_store::Result<bool> {
        Ok(self.blobs.lock().unwrap().contains_key(sha256))
    }
    async fn local_path(&self, sha256: &str) -> physical_store::Result<PathBuf> {
        Err(StoreError::NotFound(sha256.to_string()))
    }
}

// ---- devices -----------------------------------------------------------------------------------------------

pub struct FakePrinter {
    info: DeviceInfo,
    profile: PrinterProfile,
    pub state: PrinterState,
    /// What `time_lapse` answers, and the files it was asked for.
    pub time_lapse: Mutex<TimeLapse>,
    pub time_lapses_asked: Mutex<Vec<String>>,
    tx: broadcast::Sender<DeviceStatus>,
}

impl FakePrinter {
    pub fn new(id: &str, state: PrinterState) -> Arc<Self> {
        Arc::new(Self {
            info: DeviceInfo {
                id: DeviceId::from(id),
                kind: DeviceKind::Printer,
                driver: "fake".into(),
                name: format!("Printer {id}"),
                model: "Fake CC2".into(),
            },
            profile: PrinterProfile {
                bed_mm: [256.0, 256.0, 256.0],
                bed_origin: [0.0, 0.0],
                nozzle_mm: 0.4,
                preset_family: "elegoo-cc2".into(),
                materials: vec!["PLA".into(), "PETG".into()],
                time_lapse: true,
            },
            state,
            time_lapse: Mutex::new(TimeLapse::NotRecorded),
            time_lapses_asked: Mutex::default(),
            tx: broadcast::channel(4).0,
        })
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
        let mut s = DeviceStatus::offline(self.info.id.clone());
        s.state = self.state;
        if self.state == PrinterState::Printing {
            s.progress = Some(0.42);
            s.layer = Some(10);
            s.total_layers = Some(100);
            s.job_file = Some("benchy.gcode".into());
        }
        s.nozzle_c = Some(215.0);
        s.bed_c = Some(60.0);
        Ok(s)
    }
    fn subscribe(&self) -> broadcast::Receiver<DeviceStatus> {
        self.tx.subscribe()
    }
    async fn upload(&self, _: &str, _: Bytes) -> physical_device::Result<()> {
        panic!("a tool must never upload to a printer")
    }
    async fn start(&self, _: &str, _: StartOptions) -> physical_device::Result<()> {
        panic!("a tool must never start a printer")
    }
    async fn pause(&self) -> physical_device::Result<()> {
        panic!("a tool must never pause a printer")
    }
    async fn resume(&self) -> physical_device::Result<()> {
        panic!("a tool must never resume a printer")
    }
    async fn stop(&self) -> physical_device::Result<()> {
        panic!("a tool must never stop a printer")
    }
    async fn snapshot(&self) -> physical_device::Result<Bytes> {
        Ok(Bytes::from_static(&[0xFF, 0xD8, 0xFF, 0xD9]))
    }
    async fn time_lapse(&self, file_name: &str) -> physical_device::Result<TimeLapse> {
        self.time_lapses_asked
            .lock()
            .unwrap()
            .push(file_name.into());
        Ok(self.time_lapse.lock().unwrap().clone())
    }
}

#[derive(Default)]
pub struct FakeDevices(pub Vec<Arc<FakePrinter>>);

impl DeviceLookup for FakeDevices {
    fn get(&self, id: &DeviceId) -> Option<Arc<dyn PrinterDevice>> {
        self.0
            .iter()
            .find(|d| &d.info.id == id)
            .map(|d| d.clone() as Arc<dyn PrinterDevice>)
    }
    fn list(&self) -> Vec<Arc<dyn PrinterDevice>> {
        self.0
            .iter()
            .map(|d| d.clone() as Arc<dyn PrinterDevice>)
            .collect()
    }
}

// ---- print service -----------------------------------------------------------------------------------------

/// An in-memory print service. Requests, the queue order and spools live in memory; every call that a person
/// makes (cancel, reorder, start, filament changes) is recorded by name in `calls`, so a test can
/// see exactly what a tool did.
#[derive(Default)]
pub struct FakePrintService {
    pub scheduled: Mutex<Vec<ScheduledStart>>,
    pub requests: Mutex<Vec<PrintRequest>>,
    pub spools: Mutex<Vec<Spool>>,
    pub filed: Mutex<Vec<NewPrintRequest>>,
    /// Queue order (ids not listed follow in filing order).
    pub order: Mutex<Vec<PrintRequestId>>,
    /// Names of the person-side calls made, in order: `cancel:<actor>`, `reorder`,
    /// `start_next:<device>`, `add_spool`, `load_spool`, `set_spool_weight`,
    /// `remove_spool`.
    pub calls: Mutex<Vec<String>>,
    pub refuse_with: Mutex<Option<String>>,
    pub refuse_schedule_with: Mutex<Option<String>>,
    pub cancel_reason: Mutex<Option<String>>,
}

impl FakePrintService {
    pub fn set_state(&self, id: &PrintRequestId, state: PrintRequestState) {
        for r in self.requests.lock().unwrap().iter_mut() {
            if &r.id == id {
                r.state = state;
            }
        }
    }
    pub fn state_of(&self, id: &PrintRequestId) -> Option<PrintRequestState> {
        self.requests
            .lock()
            .unwrap()
            .iter()
            .find(|r| &r.id == id)
            .map(|r| r.state)
    }
    pub fn called(&self) -> Vec<String> {
        self.calls.lock().unwrap().clone()
    }
    fn record(&self, call: impl Into<String>) {
        self.calls.lock().unwrap().push(call.into());
    }
    fn with_request<T>(
        &self,
        id: &PrintRequestId,
        f: impl FnOnce(&mut PrintRequest) -> T,
    ) -> physical_printing::Result<T> {
        let mut all = self.requests.lock().unwrap();
        let r = all
            .iter_mut()
            .find(|r| &r.id == id)
            .ok_or_else(|| PrintError::NotFound(id.to_string()))?;
        Ok(f(r))
    }
}

#[async_trait]
impl PrintService for FakePrintService {
    async fn file_request(&self, new: NewPrintRequest) -> physical_printing::Result<PrintRequest> {
        if let Some(why) = self.refuse_with.lock().unwrap().clone() {
            return Err(PrintError::Refused(why));
        }
        self.filed.lock().unwrap().push(new.clone());
        let req = PrintRequest {
            id: PrintRequestId::new(),
            device_id: new.device_id,
            title: new.title,
            file_name: Some(new.file_name),
            note: new.note,
            model: new.model,
            gcode: new.gcode,
            summary: PrintSummary {
                weight_g: 12.5,
                time_s: 3600,
                layers: 100,
                material: new.material,
                nozzle_c: 215.0,
                bed_c: 60.0,
                preset_family: new.preset_family,
                settings: new.settings,
                size_mm: Some([80.0, 80.0, 24.0]),
            },
            spool_id: new.spool_id,
            time_lapse: new.time_lapse,
            state: PrintRequestState::Queued,
            created: Ts::now(),
            updated: Ts::now(),
            reason: None,
        };
        self.requests.lock().unwrap().push(req.clone());
        Ok(req)
    }
    async fn get(&self, id: &PrintRequestId) -> physical_printing::Result<PrintRequest> {
        self.requests
            .lock()
            .unwrap()
            .iter()
            .find(|r| &r.id == id)
            .cloned()
            .ok_or_else(|| PrintError::NotFound(id.to_string()))
    }
    async fn request_of_file(
        &self,
        device_id: &DeviceId,
        file: &str,
    ) -> physical_printing::Result<Option<PrintRequest>> {
        let all = self.requests.lock().unwrap();
        Ok(all
            .iter()
            .find(|r| &r.device_id == device_id && r.printer_file() == file)
            .cloned())
    }
    async fn queue(&self) -> physical_printing::Result<QueueView> {
        let all = self.requests.lock().unwrap().clone();
        let order = self.order.lock().unwrap().clone();
        let mut queue: Vec<PrintRequest> = all
            .iter()
            .filter(|r| r.state == PrintRequestState::Queued)
            .cloned()
            .collect();
        queue.sort_by_key(|r| {
            order
                .iter()
                .position(|id| id == &r.id)
                .unwrap_or(usize::MAX)
        });
        Ok(QueueView {
            queue,
            active: all
                .iter()
                .filter(|r| r.state == PrintRequestState::Running)
                .cloned()
                .collect(),
            scheduled: self.scheduled.lock().unwrap().clone(),
            on_printer: vec![],
        })
    }
    async fn cancel(
        &self,
        id: &PrintRequestId,
        by: Actor,
    ) -> physical_printing::Result<PrintRequest> {
        self.record(format!("cancel:{by:?}"));
        self.with_request(id, |r| {
            r.state = PrintRequestState::Cancelled;
            r.reason = self.cancel_reason.lock().unwrap().clone();
            r.clone()
        })
    }
    async fn reorder(&self, order: Vec<PrintRequestId>) -> physical_printing::Result<()> {
        self.record("reorder");
        *self.order.lock().unwrap() = order;
        Ok(())
    }
    async fn remove_from_queue(
        &self,
        id: &PrintRequestId,
        by: Actor,
    ) -> physical_printing::Result<PrintRequest> {
        self.record(format!("remove:{by:?}"));
        self.with_request(id, |r| {
            if r.state != PrintRequestState::Queued {
                return Err(PrintError::Refused("not waiting in the queue".into()));
            }
            r.state = PrintRequestState::Cancelled;
            Ok(r.clone())
        })?
    }
    async fn start_next(
        &self,
        device_id: &DeviceId,
        bed_clear: bool,
        filament_loaded: bool,
        level_bed: bool,
    ) -> physical_printing::Result<PrintRequest> {
        self.record(format!(
            "start_next:{device_id}:bed={bed_clear}:filament={filament_loaded}:level={level_bed}"
        ));
        if let Some(why) = self.refuse_with.lock().unwrap().clone() {
            return Err(PrintError::Refused(why));
        }
        if !(bed_clear && filament_loaded) {
            return Err(PrintError::Refused("the person has not confirmed".into()));
        }
        let queue = self.queue().await?.queue;
        let next = queue
            .into_iter()
            .find(|r| &r.device_id == device_id)
            .ok_or_else(|| PrintError::Refused(format!("nothing queued for {device_id}")))?;
        self.with_request(&next.id, |r| {
            r.state = PrintRequestState::Running;
            r.clone()
        })
    }
    async fn start_request(
        &self,
        id: &PrintRequestId,
        bed_clear: bool,
        filament_loaded: bool,
        level_bed: bool,
    ) -> physical_printing::Result<PrintRequest> {
        self.record(format!(
            "start_request:{id}:bed={bed_clear}:filament={filament_loaded}:level={level_bed}"
        ));
        if let Some(why) = self.refuse_with.lock().unwrap().clone() {
            return Err(PrintError::Refused(why));
        }
        self.with_request(id, |r| {
            r.state = PrintRequestState::Running;
            r.clone()
        })
    }
    async fn schedule_start(
        &self,
        id: &PrintRequestId,
        at: Ts,
        bed_clear: bool,
        filament_loaded: bool,
        level_bed: bool,
    ) -> physical_printing::Result<ScheduledStart> {
        self.record(format!(
            "schedule_start:{id}:bed={bed_clear}:filament={filament_loaded}"
        ));
        if let Some(why) = self.refuse_schedule_with.lock().unwrap().clone() {
            return Err(PrintError::Refused(why));
        }
        let device_id = self.with_request(id, |r| r.device_id.clone())?;
        let start = ScheduledStart {
            device_id,
            request_id: id.clone(),
            at,
            level_bed,
        };
        self.scheduled.lock().unwrap().push(start.clone());
        Ok(start)
    }
    async fn unschedule_start(
        &self,
        device_id: &DeviceId,
        _reason: &str,
    ) -> physical_printing::Result<Option<ScheduledStart>> {
        self.record(format!("unschedule:{device_id}"));
        let mut all = self.scheduled.lock().unwrap();
        let at = all.iter().position(|s| &s.device_id == device_id);
        Ok(at.map(|i| all.remove(i)))
    }
    fn bed_uses(&self, _device_id: &DeviceId) -> u64 {
        0
    }
    async fn spools(&self) -> physical_printing::Result<Vec<Spool>> {
        Ok(self.spools.lock().unwrap().clone())
    }
    async fn add_spool(&self, new: AddSpool) -> physical_printing::Result<Spool> {
        self.record("add_spool");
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
        self.spools.lock().unwrap().push(spool.clone());
        Ok(spool)
    }
    async fn load_spool(
        &self,
        id: &SpoolId,
        device: Option<DeviceId>,
    ) -> physical_printing::Result<()> {
        self.record("load_spool");
        let mut spools = self.spools.lock().unwrap();
        if !spools.iter().any(|s| &s.id == id) {
            return Err(PrintError::NotFound(id.to_string()));
        }
        if let Some(d) = &device {
            for s in spools
                .iter_mut()
                .filter(|s| s.loaded_in.as_ref() == Some(d))
            {
                s.loaded_in = None;
            }
        }
        let spool = spools
            .iter_mut()
            .find(|s| &s.id == id)
            .expect("spool existence checked above");
        spool.loaded_in = device;
        Ok(())
    }
    async fn set_spool_weight(
        &self,
        id: &SpoolId,
        remaining_g: f32,
        _note: Option<String>,
        _by: Actor,
    ) -> physical_printing::Result<Spool> {
        self.record("set_spool_weight");
        let mut spools = self.spools.lock().unwrap();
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
    async fn remove_spool(&self, id: &SpoolId) -> physical_printing::Result<()> {
        self.record("remove_spool");
        let mut spools = self.spools.lock().unwrap();
        let before = spools.len();
        spools.retain(|s| &s.id != id);
        if spools.len() == before {
            return Err(PrintError::NotFound(id.to_string()));
        }
        Ok(())
    }
}

// ---- slicer ------------------------------------------------------------------------------------------------

pub struct FakeSlicer {
    pub blobs: Arc<MemoryBlobs>,
    pub seen: Mutex<Vec<SliceRequest>>,
    pub fail: Mutex<Option<String>>,
}

impl FakeSlicer {
    pub fn new(blobs: Arc<MemoryBlobs>) -> Self {
        Self {
            blobs,
            seen: Mutex::default(),
            fail: Mutex::default(),
        }
    }
}

#[async_trait]
impl Slicer for FakeSlicer {
    async fn slice(&self, req: SliceRequest) -> physical_workers::Result<SliceResult> {
        if let Some(why) = self.fail.lock().unwrap().clone() {
            return Err(WorkerError::Reported(why));
        }
        self.seen.lock().unwrap().push(req.clone());
        let gcode = self
            .blobs
            .put(
                Bytes::from(format!(
                    "G28\n; sliced {} {}\nG1 Z0.2 F1200\nG1 X10 Y0 E0.4\nG1 Z0.4\nG1 X0 Y0 E0.8\n\
                     ; filament used [mm] = 1500.00\n\
                     ; estimated printing time (normal mode) = 1h 2m 5s\n",
                    req.material, req.preset_family
                )),
                Some("out.gcode".into()),
                Some("text/x.gcode".into()),
            )
            .await
            .map_err(|e| WorkerError::Crashed(e.to_string()))?;
        Ok(SliceResult {
            gcode,
            log: "slicing done\n".into(),
        })
    }
    fn presets(&self) -> Vec<PresetFamily> {
        vec![PresetFamily {
            family: "elegoo-cc2".into(),
            model: Some("Elegoo Centauri Carbon 2".into()),
            bed_mm: Some([256.0, 256.0, 256.0]),
            bed_origin: Some([0.0, 0.0]),
            nozzle_mm: Some(0.4),
            materials: vec!["PLA".into(), "PETG".into(), "ABS".into()],
            qualities: vec![
                Quality::Fine,
                Quality::Standard,
                Quality::Strength,
                Quality::Draft,
            ],
        }]
    }
}

// ---- everything together -----------------------------------------------------------------------------------

/// A stand-in CAD worker: `/bin/sh <script>` prints a successful build report whose STL is `stl`.
fn fake_cad(script: &Path, stl: &Path) -> crate::tools::CadConfig {
    let report = serde_json::json!({
        "ok": true, "name": "part", "step": stl.with_extension("step"), "stl": stl,
        "bbox": {"min": [0, 0, 0], "max": [40, 20, 30], "size": [40, 20, 30]},
        "volume_mm3": 2400.0, "area_mm2": 3000.0, "solids": 1, "valid": true, "watertight": true,
        "triangles": 12, "solid_mass_pla_g": 2.97, "warnings": []
    });
    std::fs::write(script, format!("#!/bin/sh\ncat <<'EOF'\n{report}\nEOF\n")).unwrap();
    crate::tools::CadConfig {
        python: PathBuf::from("/bin/sh"),
        script: script.to_path_buf(),
    }
}

pub struct Fixture {
    pub dir: tempfile::TempDir,
    /// The simulation store (in the fixture's temp dir), with `fake` installed and `ghost` not.
    pub sims: crate::tools::SimsDeps,
    pub workspace: PathBuf,
    pub blobs: Arc<MemoryBlobs>,
    pub printing: Arc<FakePrintService>,
    pub slicer: Arc<FakeSlicer>,
    pub devices: Arc<FakeDevices>,
    pub cad: crate::tools::CadConfig,
}

impl Fixture {
    pub fn new() -> Self {
        let dir = tempfile::tempdir().unwrap();
        let workspace = dir.path().join("workspace");
        std::fs::create_dir_all(&workspace).unwrap();
        std::fs::write(workspace.join("part.stl"), b"solid part\nendsolid part\n").unwrap();
        std::fs::write(workspace.join("part.step"), b"ISO-10303-21;\n").unwrap();
        std::fs::write(workspace.join("part.gcode"), b"G28\nG1 X1 Y1 E1\nM104 S0\n").unwrap();
        std::fs::write(workspace.join("part.py"), b"result = None\n").unwrap();
        let blobs = Arc::new(MemoryBlobs::default());
        let store = Store::new(dir.path().join("sims"));
        store.ensure_dirs().unwrap();
        install_fake_env(&store, "fake");
        let (fake, ghost) = (sim_toml("fake"), sim_toml("ghost"));
        let catalog =
            Catalog::from_sources(&[("fake.toml", fake.as_str()), ("ghost.toml", ghost.as_str())])
                .unwrap();
        let runs = RunManager::new(store.clone(), catalog.clone(), 2);
        Self {
            sims: crate::tools::SimsDeps {
                store,
                catalog,
                runs,
                installs: Default::default(),
            },
            slicer: Arc::new(FakeSlicer::new(blobs.clone())),
            blobs,
            printing: Arc::default(),
            devices: Arc::new(FakeDevices(vec![FakePrinter::new(
                "dev_one",
                PrinterState::Idle,
            )])),
            cad: fake_cad(&dir.path().join("fake_cad.sh"), &workspace.join("part.stl")),
            dir,
            workspace,
        }
    }

    pub fn feedback_file(&self) -> PathBuf {
        self.dir.path().join("feedback.jsonl")
    }

    pub fn observations_file(&self) -> PathBuf {
        self.dir.path().join("observations.jsonl")
    }

    pub fn print_log_file(&self) -> PathBuf {
        self.dir.path().join("print-log.jsonl")
    }

    pub fn deps(&self) -> crate::ToolDeps {
        crate::ToolDeps {
            blobs: self.blobs.clone(),
            printing: self.printing.clone(),
            slicer: self.slicer.clone(),
            devices: self.devices.clone(),
            cad: self.cad.clone(),
            feedback_file: self.feedback_file(),
            pictures_dir: self.dir.path().join("pictures"),
            world: std::sync::Arc::new(crate::WorldLog::new(self.observations_file())),
            sims: self.sims.clone(),
            print_log: Some(std::sync::Arc::new(crate::PrintLog::new(
                self.print_log_file(),
            ))),
            show_photos_to_agent: false,
            agent_summary_model: None,
        }
    }

    /// A request in `state` on printer `device`, put straight into the fake (not filed through the tool, so the
    /// `filed` record stays empty). Queued requests join the queue in the order they are put in.
    pub fn put_request(&self, device: &str, state: PrintRequestState) -> PrintRequestId {
        let req = PrintRequest {
            id: PrintRequestId::new(),
            device_id: DeviceId::from(device),
            title: format!("Seeded on {device}"),
            file_name: None,
            note: "seeded for a test".into(),
            model: None,
            gcode: BlobRef {
                sha256: "c".repeat(64),
                size: 1,
                name: Some("seeded.gcode".into()),
                media_type: None,
            },
            summary: PrintSummary {
                weight_g: 5.0,
                time_s: 600,
                layers: 10,
                material: "PLA".into(),
                nozzle_c: 215.0,
                bed_c: 60.0,
                preset_family: "elegoo-cc2".into(),
                settings: Default::default(),
                size_mm: None,
            },
            spool_id: None,
            time_lapse: false,
            state,
            created: Ts::now(),
            updated: Ts::now(),
            reason: None,
        };
        let id = req.id.clone();
        if state == PrintRequestState::Queued {
            self.printing.order.lock().unwrap().push(id.clone());
        }
        self.printing.requests.lock().unwrap().push(req);
        id
    }

    /// One queued request on `dev_one` and one spool, put straight into the fake. For tests of tools that
    /// act on something already there.
    pub fn seed(&self) -> (PrintRequestId, SpoolId) {
        let req = self.put_request("dev_one", PrintRequestState::Queued);
        let spool = SpoolId::from("spool_seed");
        self.printing.spools.lock().unwrap().push(Spool {
            id: spool.clone(),
            material: "PLA".into(),
            color: "white".into(),
            brand: None,
            diameter_mm: 1.75,
            initial_g: 1000.0,
            remaining_g: 1000.0,
            loaded_in: None,
        });
        (req, spool)
    }

    pub fn registry(&self) -> crate::ToolRegistry {
        crate::standard_registry(self.deps())
    }

    pub fn ctx(&self, mode: PermissionMode) -> ToolContext {
        ctx_with(mode, vec![self.workspace.clone()])
    }
}

/// A valid input for each standard tool, for tests that run them all. File paths are absolute, inside the
/// fixture's workspace, as the agents send them. Tools that act on a request or spool use the first one in the
/// fake: call [`Fixture::seed`] first.
pub fn sample_input(f: &Fixture, tool: &str) -> serde_json::Value {
    use serde_json::json;
    let at = |name: &str| f.workspace.join(name).display().to_string();
    let first_request = || {
        f.printing
            .requests
            .lock()
            .unwrap()
            .first()
            .map(|r| r.id.to_string())
            .expect("call Fixture::seed first")
    };
    let first_spool = || {
        f.printing
            .spools
            .lock()
            .unwrap()
            .first()
            .map(|s| s.id.to_string())
            .expect("call Fixture::seed first")
    };
    match tool {
        "list_devices"
        | "queue_status"
        | "list_filament"
        | "list_presets"
        | "list_feedback"
        | "recall_observations" => json!({}),
        "printer_status" | "printer_snapshot" => json!({"device_id": "dev_one"}),
        "show_card" => json!({"view": "queue"}),
        "slice_model" => json!({
            "model_path": at("part.stl"), "preset_family": "elegoo-cc2", "material": "PLA",
            "quality": "standard", "supports": false
        }),
        "file_print_request" => json!({
            "device_id": "dev_one", "title": "Part", "file_name": "bracket", "note": "A test part",
            "gcode_path": at("part.gcode"), "material": "PLA", "preset_family": "elegoo-cc2"
        }),
        "cad_build" => json!({"source": at("part.py")}),
        "cad_inspect" => json!({"file": at("part.step")}),
        "cad_look" => json!({"file": at("part.step"), "views": ["iso"]}),
        "start_print" => {
            json!({"request_id": first_request(), "bed_clear": true, "filament_loaded": true})
        }
        "export_time_lapse" => {
            json!({"request_id": first_request(), "folder": f.workspace.display().to_string()})
        }
        "cancel_print" => json!({"request_id": first_request()}),
        "unschedule_print" => json!({"device_id": "dev_one"}),
        "reorder_queue" => json!({"order": [first_request()]}),
        "remove_from_queue" => {
            json!({"request_id": f.put_request("dev_one", PrintRequestState::Queued)})
        }
        "add_spool" => json!({"material": "PETG", "color": "black", "initial_g": 1000}),
        "set_spool_weight" => json!({"spool_id": first_spool(), "remaining_g": 640}),
        "load_spool" | "remove_spool" | "spool_history" => json!({"spool_id": first_spool()}),
        "physical_briefing" => json!({}),
        "file_feedback" => json!({"kind": "complaint", "title": "Slow", "details": "It was slow."}),
        "record_observation" => json!({"kind": "printer", "text": "The bed runs 5 C cold."}),
        "preview_data" => {
            let sha = "ab".repeat(32);
            f.blobs.blobs.lock().unwrap().insert(
                sha.clone(),
                Bytes::from_static(
                    b"solid t\nfacet normal 0 0 1\nouter loop\nvertex 0 0 0\nvertex 1 0 0\nvertex 0 1 0\n\
                      endloop\nendfacet\nendsolid t\n",
                ),
            );
            json!({"kind": "model", "sha256": sha})
        }
        "list_simulators" | "clean_simulator_cache" | "simulation_status" => json!({}),
        "simulator_info" | "uninstall_simulator" => json!({"simulator": "fake"}),
        // `wait_s` makes the call wait for the outcome, so the refusal is there when the call returns.
        "install_simulator" => json!({"simulator": "fake", "wait_s": 30}),
        "run_simulation" => json!({
            "simulator": "fake",
            "program": "work",
            "args": ["-v"],
            "cwd": f.workspace.display().to_string(),
            "wait_s": 30,
            "question": "Does the fake run?",
            "decision": "If not, fix the fake.",
            "assumptions": "Test only.",
        }),
        "cancel_simulation" => json!({"run_id": "run_missing"}),
        "show_simulation" => json!({
            "view": "field",
            "title": "Fake result",
            "results": [{"run_id": "run_missing", "path": at("result.vtu")}],
            "verdict": "ok",
            "reason": "Test only.",
        }),
        other => panic!("no sample input for {other}"),
    }
}

// ---- simulators ----------------------------------------------------------------------------------------------

/// A catalog entry for a fake simulator `id` that runs on linux-64. Its programs are the scripts of
/// [`install_fake_env`].
pub fn sim_toml(id: &str) -> String {
    format!(
        r#"
id = "{id}"
name = "Fake {id}"
version = "1.0"
summary = "A stand-in simulator for tests."
domains = ["fea"]
homepage = "https://example.invalid"
license = "MIT"
gpu = "none"
approx_size_mb = 1
platforms = ["linux-64"]
channels = ["conda-forge"]
specs = ["{id} ==1.0"]
programs = ["work", "sleepy", "fail", "envprint"]

[results]
formats = ["vtu"]
how = "Test only."

[check]
program = "work"
args = ["-v"]
expect = "1.0"

[usage]
notes = "Test only: run `work` in the folder you pass."
"#
    )
}

/// Makes `id` an installed simulator without any network: its environment's `bin/` holds the fake programs (shell
/// scripts) and its receipt is written, so `physical-sims` sees it as installed.
pub fn install_fake_env(store: &Store, id: &str) {
    use std::os::unix::fs::PermissionsExt;
    let bin = store.env_dir(id).join("bin");
    std::fs::create_dir_all(&bin).unwrap();
    let scripts = [
        (
            "work",
            "#!/bin/sh\necho 'out line'\necho 'err line' >&2\necho hi > created.txt\necho more >> input.txt\n",
        ),
        ("sleepy", "#!/bin/sh\nsleep 30\n"),
        ("fail", "#!/bin/sh\necho boom >&2\nexit 3\n"),
        ("envprint", "#!/bin/sh\nenv\n"),
    ];
    for (name, body) in scripts {
        let path = bin.join(name);
        std::fs::write(&path, body).unwrap();
        std::fs::set_permissions(&path, std::fs::Permissions::from_mode(0o755)).unwrap();
    }
    Receipt {
        id: id.into(),
        catalog_version: "1.0".into(),
        specs: vec![format!("{id} ==1.0")],
        packages: vec![],
        installed_at: "2026-12-08T10:00:00+00:00".into(),
        check_output: "fake 1.0".into(),
        size_bytes: 0,
        exclusive_bytes: 0,
    }
    .write_atomic(&store.receipt_path(id))
    .unwrap();
}
