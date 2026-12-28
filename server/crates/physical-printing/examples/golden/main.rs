//! Records the print manager's behaviour as golden files in `server/tests/golden/printing/`.
//!
//! `cargo run --release -p physical-printing --example golden`
//!
//! Every scenario is a JSON script. This program interprets the script against the real `PrintManager` with an
//! in-memory log, blob store and fake printers, and writes back the script together with what happened.

use async_trait::async_trait;
use bytes::Bytes;
use physical_device::{DeviceError, DeviceLookup, PrinterDevice, StartOptions};
use physical_gcode::{Check, GcodeReport};
use physical_printing::*;
use physical_store::{BlobStore, EventStore, StoreError};
use physical_types::api::v1::AddSpool;
use physical_types::device::{DeviceInfo, DeviceKind, DeviceStatus, PrinterProfile, PrinterState};
use physical_types::event::{Actor, Event, StoredEvent};
use physical_types::*;
use serde_json::{Map, Value, json};
use sha2::{Digest, Sha256};
use std::collections::{BTreeMap, HashMap};
use std::sync::atomic::{AtomicBool, AtomicU64, AtomicUsize, Ordering::SeqCst};
use std::sync::{Arc, Mutex};
use std::time::Duration;
use tokio::sync::{Notify, broadcast};

mod scenarios;

/// The fixed time every recorded timestamp is relative to.
const BASE: i64 = 1_800_000_000_000;

#[derive(Default)]
struct Clock {
    /// Real time at the start of a scenario: the manager reads the real clock in two places.
    t0: i64,
    offset: AtomicU64,
}
impl Clock {
    fn at(&self, ms: i64) -> Ts {
        Ts(self.t0 + ms)
    }
    fn now(&self) -> Ts {
        self.at(self.offset.load(SeqCst) as i64)
    }
}

// ---- the log --------------------------------------------------------------------------------------------------

struct Store {
    rows: Mutex<Vec<StoredEvent>>,
    tx: broadcast::Sender<StoredEvent>,
    clock: Arc<Clock>,
    fail: AtomicBool,
}

#[async_trait]
impl EventStore for Store {
    async fn append(&self, stream: &StreamId, events: Vec<Event>) -> physical_store::Result<Vec<StoredEvent>> {
        if self.fail.load(SeqCst) {
            return Err(StoreError::Other("disk full".into()));
        }
        let mut rows = self.rows.lock().unwrap();
        let mut out = Vec::new();
        for e in events {
            let mut event = Event::decode(&e.type_name(), e.version(), e.to_json());
            if let Event::DeviceStateChanged { status } = &mut event {
                status.ts = self.clock.now();
            }
            let row = StoredEvent { seq: rows.len() as i64 + 1, ts: self.clock.now(), stream: stream.clone(), event };
            rows.push(row.clone());
            out.push(row);
        }
        Ok(out)
    }
    async fn read_stream(&self, stream: &StreamId, after: i64) -> physical_store::Result<Vec<StoredEvent>> {
        Ok(self.rows.lock().unwrap().iter().filter(|r| &r.stream == stream && r.seq > after).cloned().collect())
    }
    async fn read_all(&self, after: i64, limit: usize) -> physical_store::Result<Vec<StoredEvent>> {
        Ok(self.rows.lock().unwrap().iter().filter(|r| r.seq > after).take(limit).cloned().collect())
    }
    async fn head_seq(&self) -> physical_store::Result<i64> {
        Ok(self.rows.lock().unwrap().len() as i64)
    }
    fn subscribe(&self) -> broadcast::Receiver<StoredEvent> {
        self.tx.subscribe()
    }
}

/// A row as the SQLite store keeps it: `data` is the exact text of the `data` column.
fn row_json(r: &StoredEvent) -> Value {
    json!({"seq": r.seq, "ts": r.ts.0, "stream": r.stream.key(), "type": r.event.type_name(), "v": 1,
           "data": serde_json::to_string(&r.event.to_json()).unwrap()})
}

// ---- blobs ----------------------------------------------------------------------------------------------------

#[derive(Default)]
struct Blobs {
    files: Mutex<HashMap<String, Bytes>>,
    /// The next `get` waits for `release`.
    hold: AtomicBool,
    entered: AtomicUsize,
    release: Notify,
}

#[async_trait]
impl BlobStore for Blobs {
    async fn put(&self, data: Bytes, name: Option<String>, media_type: Option<String>) -> physical_store::Result<BlobRef> {
        let sha256 = hex::encode(Sha256::digest(&data));
        let size = data.len() as u64;
        self.files.lock().unwrap().insert(sha256.clone(), data);
        Ok(BlobRef { sha256, size, name, media_type })
    }
    async fn get(&self, sha256: &str) -> physical_store::Result<Bytes> {
        if self.hold.swap(false, SeqCst) {
            self.entered.fetch_add(1, SeqCst);
            self.release.notified().await;
        }
        self.files.lock().unwrap().get(sha256).cloned().ok_or_else(|| StoreError::NotFound(format!("blob {sha256}")))
    }
    async fn exists(&self, sha256: &str) -> physical_store::Result<bool> {
        Ok(self.files.lock().unwrap().contains_key(sha256))
    }
    async fn local_path(&self, sha256: &str) -> physical_store::Result<std::path::PathBuf> {
        Err(StoreError::NotFound(sha256.to_string()))
    }
}

// ---- printers -------------------------------------------------------------------------------------------------

#[derive(Default)]
struct Behaviour {
    upload: String,
    start: String,
    stop: String,
    status: String,
}

struct Printer {
    info: DeviceInfo,
    profile: PrinterProfile,
    current: Mutex<DeviceStatus>,
    tx: broadcast::Sender<DeviceStatus>,
    how: Mutex<Behaviour>,
    calls: Arc<Mutex<Vec<Value>>>,
    index: usize,
    entered: AtomicUsize,
    release: Notify,
}

fn device_failure(kind: &str, what: &str) -> DeviceError {
    match kind {
        "refused" => DeviceError::Refused(what.into()),
        "unsupported" => DeviceError::Unsupported(what.into()),
        "other" => DeviceError::Other(what.into()),
        _ => DeviceError::Unreachable(what.into()),
    }
}

#[async_trait]
impl PrinterDevice for Printer {
    fn info(&self) -> &DeviceInfo {
        &self.info
    }
    fn profile(&self) -> &PrinterProfile {
        &self.profile
    }
    async fn status(&self) -> physical_device::Result<DeviceStatus> {
        let how = self.how.lock().unwrap().status.clone();
        match how.as_str() {
            "" | "ok" => Ok(self.current.lock().unwrap().clone()),
            "refused" => Err(device_failure("refused", "not now")),
            k => Err(device_failure(k, "no route to host")),
        }
    }
    fn subscribe(&self) -> broadcast::Receiver<DeviceStatus> {
        self.tx.subscribe()
    }
    async fn upload(&self, file_name: &str, data: Bytes) -> physical_device::Result<()> {
        self.entered.fetch_add(1, SeqCst);
        if self.how.lock().unwrap().upload == "hold" {
            self.release.notified().await;
        }
        let how = self.how.lock().unwrap().upload.clone();
        let ok = matches!(how.as_str(), "" | "ok" | "hold");
        self.calls.lock().unwrap().push(json!({"printer": self.index, "call": "upload", "file": file_name,
            "size": data.len(), "sha256": hex::encode(Sha256::digest(&data)), "ok": ok}));
        match how.as_str() {
            "" | "ok" | "hold" => Ok(()),
            "refused" => Err(device_failure("refused", "storage full")),
            k => Err(device_failure(k, "connection reset")),
        }
    }
    async fn start(&self, file_name: &str, opts: StartOptions) -> physical_device::Result<()> {
        let how = self.how.lock().unwrap().start.clone();
        self.calls.lock().unwrap().push(json!({"printer": self.index, "call": "start", "file": file_name,
            "level_bed": opts.level_bed, "time_lapse": opts.time_lapse, "ok": matches!(how.as_str(), "" | "ok")}));
        match how.as_str() {
            "" | "ok" => Ok(()),
            "refused" => Err(device_failure("refused", "door open")),
            k => Err(device_failure(k, "no answer")),
        }
    }
    async fn pause(&self) -> physical_device::Result<()> {
        Ok(())
    }
    async fn resume(&self) -> physical_device::Result<()> {
        Ok(())
    }
    async fn stop(&self) -> physical_device::Result<()> {
        let how = self.how.lock().unwrap().stop.clone();
        self.calls.lock().unwrap().push(json!({"printer": self.index, "call": "stop", "ok": matches!(how.as_str(), "" | "ok")}));
        match how.as_str() {
            "" | "ok" => Ok(()),
            k => Err(device_failure(k, "no route")),
        }
    }
}

#[derive(Default)]
struct Devices(Mutex<Vec<Arc<Printer>>>);

impl DeviceLookup for Devices {
    fn get(&self, id: &DeviceId) -> Option<Arc<dyn PrinterDevice>> {
        self.0.lock().unwrap().iter().find(|d| &d.info.id == id).map(|d| d.clone() as Arc<dyn PrinterDevice>)
    }
    fn list(&self) -> Vec<Arc<dyn PrinterDevice>> {
        self.0.lock().unwrap().iter().map(|d| d.clone() as Arc<dyn PrinterDevice>).collect()
    }
}

// ---- the analyzer ---------------------------------------------------------------------------------------------

fn default_report() -> Value {
    json!({"layers": 120, "time_s": 5400, "filament_g": 42.5, "max_nozzle_c": 220.0, "max_bed_c": 60.0,
           "bounds_mm": [10.0, 10.0, 0.2, 90.0, 90.0, 24.0],
           "checks": [{"name": "homes_first", "ok": true, "detail": "G28 before the first move"}]})
}

/// Non-finite numbers are written as the strings "nan", "inf" and "-inf".
fn num(v: &Value) -> f32 {
    match v.as_str() {
        Some("nan") => f32::NAN,
        Some("inf") => f32::INFINITY,
        Some("-inf") => f32::NEG_INFINITY,
        _ => v.as_f64().expect("a number") as f32,
    }
}

struct Analyzer {
    report: Mutex<Value>,
    calls: AtomicUsize,
}

impl GcodeAnalyzer for Analyzer {
    fn analyze(&self, _: &str, _: &PrinterProfile, _: &str) -> GcodeReport {
        self.calls.fetch_add(1, SeqCst);
        let r = self.report.lock().unwrap().clone();
        let b = &r["bounds_mm"];
        GcodeReport {
            layers: r["layers"].as_u64().unwrap() as u32,
            time_s: r["time_s"].as_u64().unwrap() as u32,
            filament_mm: 14_000.0,
            filament_g: num(&r["filament_g"]),
            max_nozzle_c: num(&r["max_nozzle_c"]),
            max_bed_c: num(&r["max_bed_c"]),
            bounds_mm: std::array::from_fn(|i| num(&b[i])),
            checks: r["checks"]
                .as_array()
                .unwrap()
                .iter()
                .map(|c| Check {
                    name: c["name"].as_str().unwrap().into(),
                    ok: c["ok"].as_bool().unwrap(),
                    detail: c["detail"].as_str().unwrap().into(),
                })
                .collect(),
            material: "PLA".into(),
            layer_height_mm: 0.2,
            first_layer_z_mm: 0.2,
            extruded_mm: 14_000.0,
            time_estimated: false,
            slicer_filament_g: None,
        }
    }
}

// ---- the interpreter ------------------------------------------------------------------------------------------

type Joined = tokio::task::JoinHandle<Value>;

struct Run {
    clock: Arc<Clock>,
    store: Arc<Store>,
    blobs: Arc<Blobs>,
    devices: Arc<Devices>,
    printers: Vec<Arc<Printer>>,
    analyzer: Arc<Analyzer>,
    mgr: Arc<PrintManager>,
    config: Value,
    calls: Arc<Mutex<Vec<Value>>>,
    saved: HashMap<String, Value>,
    tasks: HashMap<String, Joined>,
    seen_rows: usize,
    seen_calls: usize,
}

fn config_of(v: &Value) -> PrintConfig {
    let ms = |k: &str| Duration::from_millis(v[k].as_u64().unwrap_or_else(|| panic!("config {k}")));
    PrintConfig {
        offline_grace: ms("offline_grace_ms"),
        start_grace: ms("start_grace_ms"),
        done_progress: v["done_progress"].as_f64().unwrap() as f32,
        poll_interval: ms("poll_interval_ms"),
        rescan_interval: ms("rescan_interval_ms"),
        queue_automation: v["queue_automation"].as_bool().unwrap(),
        queue_interval: ms("queue_interval_ms"),
        schedule_window: ms("schedule_window_ms"),
        stage_retry: ms("stage_retry_ms"),
        send_timeout: ms("send_timeout_ms"),
    }
}

fn base_config() -> Value {
    json!({"offline_grace_ms": 120_000, "start_grace_ms": 0, "done_progress": 0.98, "poll_interval_ms": 20,
           "rescan_interval_ms": 20, "queue_automation": true, "queue_interval_ms": 5000,
           "schedule_window_ms": 900_000, "stage_retry_ms": 60_000, "send_timeout_ms": 180_000})
}

fn state_of(v: &Value) -> PrinterState {
    serde_json::from_value(v.clone()).expect("printer state")
}

fn actor(v: &Value) -> Actor {
    match v.as_str().unwrap_or("person") {
        "agent" => Actor::Agent,
        "system" => Actor::System,
        _ => Actor::Person,
    }
}

fn outcome<T: serde::Serialize>(r: Result<T>) -> Value {
    match r {
        Ok(v) => json!({"ok": serde_json::to_value(v).unwrap()}),
        Err(e) => {
            let kind = match e {
                PrintError::NotFound(_) => "not_found",
                PrintError::Refused(_) => "refused",
                PrintError::Other(_) => "other",
            };
            json!({"error": {"kind": kind, "text": e.to_string()}})
        }
    }
}

fn text(v: &Value) -> String {
    v.as_str().unwrap_or_else(|| panic!("a string, got {v}")).to_owned()
}
fn opt_text(v: &Value) -> Option<String> {
    v.as_str().map(str::to_owned)
}
fn flag(v: &Value, or: bool) -> bool {
    v.as_bool().unwrap_or(or)
}

impl Run {
    fn subst(&self, v: &Value) -> Value {
        match v {
            Value::String(s) if s.starts_with('$') => {
                self.saved.get(&s[1..]).unwrap_or_else(|| panic!("nothing saved as {s}")).clone()
            }
            Value::Array(a) => Value::Array(a.iter().map(|x| self.subst(x)).collect()),
            Value::Object(o) => Value::Object(o.iter().map(|(k, x)| (k.clone(), self.subst(x))).collect()),
            other => other.clone(),
        }
    }

    fn printer(&self, v: &Value) -> Arc<Printer> {
        self.printers[v.as_u64().unwrap_or(0) as usize].clone()
    }
    /// A printer index, or a literal device id.
    fn device_id(&self, v: &Value) -> DeviceId {
        match v.as_str() {
            Some(s) => DeviceId::from(s),
            None => self.printer(v).info.id.clone(),
        }
    }

    async fn open(&self) -> Result<Arc<PrintManager>> {
        PrintManager::open_with(
            self.store.clone(),
            self.blobs.clone(),
            self.devices.clone(),
            self.analyzer.clone(),
            config_of(&self.config),
        )
        .await
    }

    fn set_status(&self, step: &Value) -> DeviceStatus {
        let p = self.printer(&step["printer"]);
        let mut s = DeviceStatus::offline(p.info.id.clone());
        s.ts = self.clock.now();
        s.state = state_of(&step["state"]);
        s.progress = step["progress"].as_f64().map(|v| v as f32);
        s.layer = step["layer"].as_u64().map(|v| v as u32);
        s.total_layers = step["total_layers"].as_u64().map(|v| v as u32);
        s.job_file = opt_text(&step["job_file"]);
        s.job_cancelled = flag(&step["job_cancelled"], false);
        s.message = opt_text(&step["message"]);
        *p.current.lock().unwrap() = s.clone();
        let _ = p.tx.send(s.clone());
        s
    }

    /// A call that can be run in the background (`spawn`).
    fn call(&self, step: Value) -> impl Future<Output = Value> + Send + 'static {
        let mgr = self.mgr.clone();
        let device = (!step["printer"].is_null()).then(|| self.device_id(&step["printer"]));
        async move {
            let bed = flag(&step["bed_clear"], true);
            let loaded = flag(&step["filament_loaded"], true);
            let level = flag(&step["level_bed"], false);
            match text(&step["op"]).as_str() {
                "start_next" => outcome(mgr.start_next(&device.unwrap(), bed, loaded, level).await),
                "start_request" => {
                    let id = PrintRequestId::from(text(&step["id"]));
                    outcome(mgr.start_request(&id, bed, loaded, level).await)
                }
                "stage_queue" => {
                    mgr.stage_queue().await;
                    json!({"ok": null})
                }
                "start_due" => unreachable!(),
                other => panic!("{other} cannot be spawned"),
            }
        }
    }

    async fn step(&mut self, step: &Value) -> Value {
        let s = self.subst(step);
        let id = || PrintRequestId::from(text(&s["id"]));
        let spool = || SpoolId::from(text(&s["spool"]));
        let now = |k: &str| match s[k].as_i64() {
            Some(ms) => self.clock.at(ms),
            None => self.clock.now(),
        };
        let done = json!({"ok": null});
        match text(&s["op"]).as_str() {
            "add_spool" => {
                let r = self
                    .mgr
                    .add_spool(AddSpool {
                        material: opt_text(&s["material"]).unwrap_or_else(|| "PLA".into()),
                        color: opt_text(&s["color"]).unwrap_or_else(|| "grey".into()),
                        brand: opt_text(&s["brand"]),
                        diameter_mm: (!s["diameter_mm"].is_null()).then(|| num(&s["diameter_mm"])),
                        initial_g: if s["initial_g"].is_null() { 1000.0 } else { num(&s["initial_g"]) },
                    })
                    .await;
                if let (Ok(sp), Some(name)) = (&r, s["save"].as_str()) {
                    self.saved.insert(name.into(), json!(sp.id));
                }
                outcome(r)
            }
            "load_spool" => {
                let device = (!s["printer"].is_null()).then(|| self.device_id(&s["printer"]));
                outcome(self.mgr.load_spool(&spool(), device).await)
            }
            "set_spool_weight" => outcome(
                self.mgr.set_spool_weight(&spool(), num(&s["g"]), opt_text(&s["note"]), actor(&s["by"])).await,
            ),
            "remove_spool" => outcome(self.mgr.remove_spool(&spool()).await),
            "spool_history" => outcome(self.mgr.spool_history(&spool()).await),
            "put_blob" => {
                let data = match s["hex"].as_str() {
                    Some(h) => hex::decode(h).unwrap(),
                    None => text(&s["text"]).into_bytes(),
                };
                let b = self
                    .blobs
                    .put(data.into(), opt_text(&s["name"]), opt_text(&s["media_type"]))
                    .await
                    .unwrap();
                self.saved.insert(text(&s["save"]), json!(b));
                json!({"ok": b})
            }
            "tamper_blob" => {
                let sha = text(&s["blob"]["sha256"]);
                let mut files = self.blobs.files.lock().unwrap();
                match s["text"].as_str() {
                    Some(t) => files.insert(sha, Bytes::from(t.to_owned())),
                    None => files.remove(&sha),
                };
                done
            }
            "analyzer" => {
                let mut r = default_report();
                for (k, v) in s["report"].as_object().unwrap() {
                    r[k] = v.clone();
                }
                *self.analyzer.report.lock().unwrap() = r;
                done
            }
            "file" => {
                let printer = if s["printer"].is_null() { json!(0) } else { s["printer"].clone() };
                let gcode: BlobRef = serde_json::from_value(s["gcode"].clone()).expect("gcode ref");
                let settings: BTreeMap<String, String> =
                    serde_json::from_value(s["settings"].clone()).expect("settings");
                let new = NewPrintRequest {
                    device_id: self.device_id(&printer),
                    title: text(&s["title"]),
                    file_name: text(&s["file_name"]),
                    note: text(&s["note"]),
                    model: (!s["model"].is_null()).then(|| serde_json::from_value(s["model"].clone()).unwrap()),
                    gcode,
                    material: text(&s["material"]),
                    preset_family: text(&s["preset_family"]),
                    settings,
                    spool_id: s["spool"].as_str().map(SpoolId::from),
                    time_lapse: flag(&s["time_lapse"], false),
                };
                let r = self.mgr.file_request(new).await;
                if let (Ok(req), Some(name)) = (&r, s["save"].as_str()) {
                    self.saved.insert(name.into(), json!(req.id));
                    self.saved.insert(format!("{name}_gcode"), json!(req.gcode));
                }
                outcome(r)
            }
            "start_next" | "start_request" | "stage_queue" => self.call(s).await,
            "schedule_start" => outcome(
                self.mgr
                    .schedule_start(
                        &id(),
                        self.clock.at(s["at_ms"].as_i64().unwrap()),
                        flag(&s["bed_clear"], true),
                        flag(&s["filament_loaded"], true),
                        flag(&s["level_bed"], false),
                    )
                    .await,
            ),
            "unschedule" => outcome(
                self.mgr.unschedule_start(&self.device_id(&s["printer"]), &text(&s["reason"])).await,
            ),
            "start_due" => {
                self.mgr.start_due(now("now_ms")).await;
                done
            }
            "cancel" => outcome(self.mgr.cancel(&id(), actor(&s["by"])).await),
            "remove_from_queue" => outcome(self.mgr.remove_from_queue(&id(), actor(&s["by"])).await),
            "reorder" => {
                let order = s["order"].as_array().unwrap().iter().map(|v| PrintRequestId::from(text(v))).collect();
                outcome(self.mgr.reorder(order).await)
            }
            "withdraw" => outcome(AgentPrintPort::new(self.mgr.clone()).withdraw(&id()).await),
            "get" => outcome(self.mgr.get(&id()).await),
            "queue" => outcome(self.mgr.queue().await),
            "list_requests" => json!({"ok": self.mgr.list_requests()}),
            "request_of_file" => outcome(
                self.mgr.request_of_file(&self.device_id(&s["printer"]), &text(&s["file"])).await,
            ),
            "availability" => outcome(
                self.mgr.device_availability_at(&self.device_id(&s["printer"]), now("now_ms")).await,
            ),
            "set_printer" => {
                self.set_status(&s);
                done
            }
            "report" => {
                let status = self.set_status(&s);
                outcome(self.mgr.observe_status(status, now("now_ms")).await)
            }
            "refresh_device" => outcome(self.mgr.refresh_device(&self.device_id(&s["printer"])).await),
            "check_offline" => {
                self.mgr.check_offline(now("now_ms"));
                done
            }
            "fake" => {
                let p = self.printer(&s["printer"]);
                let mut how = p.how.lock().unwrap();
                for (k, v) in s.as_object().unwrap() {
                    match k.as_str() {
                        "upload" => how.upload = text(v),
                        "start" => how.start = text(v),
                        "stop" => how.stop = text(v),
                        "status" => how.status = text(v),
                        _ => {}
                    }
                }
                done
            }
            "unregister_printer" => {
                let p = self.printer(&s["printer"]);
                self.devices.0.lock().unwrap().retain(|d| d.info.id != p.info.id);
                done
            }
            "fail_log" => {
                self.store.fail.store(flag(&s["on"], true), SeqCst);
                done
            }
            "set_clock" => {
                self.clock.offset.store(s["ms"].as_u64().unwrap(), SeqCst);
                done
            }
            "append_log" => {
                let events = s["events"]
                    .as_array()
                    .unwrap()
                    .iter()
                    .map(|e| Event::decode(&text(&e["type"]), 1, e.clone()))
                    .collect();
                let stream: StreamId = serde_json::from_value(s["stream"].clone()).expect("stream");
                self.store.append(&stream, events).await.unwrap();
                done
            }
            "restart" => {
                if let Some(o) = s["config"].as_object() {
                    for (k, v) in o {
                        self.config[k] = v.clone();
                    }
                }
                match self.open().await {
                    Ok(m) => {
                        self.mgr = m;
                        done
                    }
                    Err(e) => outcome::<()>(Err(e)),
                }
            }
            "watch" => {
                let w = self.mgr.spawn_watchers();
                tokio::time::sleep(Duration::from_millis(s["ms"].as_u64().unwrap())).await;
                drop(w);
                done
            }
            "spawn" => {
                let call = self.call(self.subst(&s["call"]));
                self.tasks.insert(text(&s["as"]), tokio::spawn(call));
                // Let it run until it blocks.
                tokio::time::sleep(Duration::from_millis(20)).await;
                done
            }
            "abort" => {
                let t = self.tasks.remove(&text(&s["task"])).unwrap();
                t.abort();
                let _ = t.await;
                done
            }
            "forget" => {
                self.tasks.remove(&text(&s["task"])).unwrap();
                done
            }
            "join" => {
                let t = self.tasks.remove(&text(&s["task"])).unwrap();
                tokio::time::timeout(Duration::from_secs(5), t).await.expect("join").unwrap()
            }
            "wait_upload" => {
                let p = self.printer(&s["printer"]);
                wait(|| p.entered.load(SeqCst) >= s["count"].as_u64().unwrap() as usize).await;
                done
            }
            "release_upload" => {
                let p = self.printer(&s["printer"]);
                p.release.notify_one();
                tokio::time::sleep(Duration::from_millis(20)).await;
                done
            }
            "hold_blob_read" => {
                self.blobs.hold.store(true, SeqCst);
                done
            }
            "wait_blob_read" => {
                let blobs = self.blobs.clone();
                wait(|| blobs.entered.load(SeqCst) >= s["count"].as_u64().unwrap() as usize).await;
                done
            }
            "release_blob_read" => {
                self.blobs.release.notify_one();
                tokio::time::sleep(Duration::from_millis(20)).await;
                done
            }
            "wait_state" => {
                let id = id();
                for _ in 0..1000 {
                    if serde_json::to_value(self.mgr.get(&id).await.unwrap().state).unwrap() == s["state"] {
                        return done;
                    }
                    tokio::time::sleep(Duration::from_millis(2)).await;
                }
                panic!("never reached {}", s["state"]);
            }
            other => panic!("unknown op {other}"),
        }
    }

    /// What a caller can see, in short form.
    async fn view(&self, mgr: &PrintManager) -> Value {
        let q = mgr.queue().await.unwrap();
        let requests: Vec<Value> = mgr
            .list_requests()
            .iter()
            .map(|r| json!({"id": r.id, "state": r.state, "reason": r.reason, "file": r.printer_file()}))
            .collect();
        let mut availability = Vec::new();
        let mut bed_uses = Vec::new();
        for p in &self.printers {
            bed_uses.push(mgr.bed_uses(&p.info.id));
            let a = match mgr.device_availability_at(&p.info.id, self.clock.now()).await {
                Ok(a) => json!({"state": a.state, "available": a.available,
                    "current": a.current.map(|r| r.id), "next": a.next.map(|r| r.id), "queued": a.queued,
                    "loaded_spool": a.loaded_spool.map(|s| s.id), "attention": a.attention}),
                Err(e) => json!({"error": e.to_string()}),
            };
            availability.push(a);
        }
        json!({
            "queue": q.queue.iter().map(|r| &r.id).collect::<Vec<_>>(),
            "active": q.active.iter().map(|r| &r.id).collect::<Vec<_>>(),
            "scheduled": q.scheduled,
            "on_printer": q.on_printer,
            "requests": requests,
            "spools": mgr.spools().await.unwrap(),
            "waiting_count": mgr.waiting_count(),
            "availability": availability,
            "bed_uses": bed_uses,
        })
    }

    fn new_rows(&mut self) -> Vec<Value> {
        let rows = self.store.rows.lock().unwrap();
        let out = rows[self.seen_rows..].iter().map(row_json).collect();
        self.seen_rows = rows.len();
        out
    }
    fn new_calls(&mut self) -> Vec<Value> {
        let calls = self.calls.lock().unwrap();
        let out = calls[self.seen_calls..].to_vec();
        self.seen_calls = calls.len();
        out
    }
}

async fn wait(mut ready: impl FnMut() -> bool) {
    for _ in 0..2000 {
        if ready() {
            return;
        }
        tokio::time::sleep(Duration::from_millis(2)).await;
    }
    panic!("waited too long");
}

async fn run(scenario: &Value) -> Value {
    let clock = Arc::new(Clock { t0: Ts::now().0, ..Clock::default() });
    let store = Arc::new(Store {
        rows: Mutex::default(),
        tx: broadcast::channel(16).0,
        clock: clock.clone(),
        fail: AtomicBool::new(false),
    });
    let blobs = Arc::new(Blobs::default());
    let devices = Arc::new(Devices::default());
    let calls = Arc::new(Mutex::new(Vec::new()));
    let profiles = scenario["printers"].as_array().unwrap();
    let mut printers = Vec::new();
    for (index, profile) in profiles.iter().enumerate() {
        let id = DeviceId::from(format!("dev_{:032x}", index + 1));
        let mut idle = DeviceStatus::offline(id.clone());
        idle.state = PrinterState::Idle;
        idle.ts = clock.now();
        let p = Arc::new(Printer {
            info: DeviceInfo {
                id,
                kind: DeviceKind::Printer,
                driver: "fake".into(),
                name: format!("printer {index}"),
                model: "Fake".into(),
            },
            profile: serde_json::from_value(profile.clone()).unwrap(),
            current: Mutex::new(idle),
            tx: broadcast::channel(64).0,
            how: Mutex::default(),
            calls: calls.clone(),
            index,
            entered: AtomicUsize::new(0),
            release: Notify::new(),
        });
        devices.0.lock().unwrap().push(p.clone());
        printers.push(p);
    }
    let analyzer = Arc::new(Analyzer { report: Mutex::new(default_report()), calls: AtomicUsize::new(0) });
    let config = scenario["config"].clone();
    let mgr = PrintManager::open_with(
        store.clone(),
        blobs.clone(),
        devices.clone(),
        analyzer.clone(),
        config_of(&config),
    )
    .await
    .unwrap();
    let mut saved = HashMap::new();
    for (i, p) in printers.iter().enumerate() {
        saved.insert(format!("printer{i}"), json!(p.info.id));
    }
    let mut r = Run {
        clock,
        store,
        blobs,
        devices,
        printers,
        analyzer,
        mgr,
        config,
        calls,
        saved,
        tasks: HashMap::new(),
        seen_rows: 0,
        seen_calls: 0,
    };

    let mut steps = Vec::new();
    for step in scenario["steps"].as_array().unwrap() {
        let result = r.step(step).await;
        let mut entry = Map::new();
        entry.insert("step".into(), step.clone());
        entry.insert("result".into(), result);
        let events = r.new_rows();
        if !events.is_empty() {
            entry.insert("events".into(), Value::Array(events));
        }
        let calls = r.new_calls();
        if !calls.is_empty() {
            entry.insert("device_calls".into(), Value::Array(calls));
        }
        entry.insert("view".into(), r.view(&r.mgr).await);
        steps.push(Value::Object(entry));
    }
    assert!(r.tasks.is_empty(), "unjoined tasks in {}", scenario["name"]);

    // A view that only says what changed is not repeated.
    let mut last = Value::Null;
    for s in &mut steps {
        if s["view"] == last {
            s.as_object_mut().unwrap().shift_remove("view");
        } else {
            last = s["view"].clone();
        }
    }

    let analyzer_calls = r.analyzer.calls.load(SeqCst);
    let final_queue = serde_json::to_value(r.mgr.queue().await.unwrap()).unwrap();
    // The server is started again over the same log: what it sees and what it writes on opening.
    r.store.fail.store(false, SeqCst);
    let restarted = r.open().await.unwrap();
    let after = r.view(&restarted).await;
    let appended = r.new_rows();

    let mut out = json!({
        "name": scenario["name"],
        "about": scenario["about"],
        "config": scenario["config"],
        "printers": scenario["printers"],
        "steps": steps,
        "analyzer_calls": analyzer_calls,
        "final_queue": final_queue,
        "after_restart": {"view": after, "events": appended},
    });
    normalise(&mut out, r.clock.t0, &r.store.rows.lock().unwrap());
    out
}

// ---- normalisation --------------------------------------------------------------------------------------------

/// Replaces generated ids by counters (in creation order, so they sort the same) and real times by `BASE` + offset.
fn normalise(out: &mut Value, t0: i64, rows: &[StoredEvent]) {
    let mut ids: Vec<(String, String)> = Vec::new();
    let mut filed: HashMap<String, i64> = HashMap::new();
    let (mut requests, mut spools) = (0, 0);
    for row in rows {
        match &row.event {
            Event::PrintRequestFiled { request } => {
                filed.insert(request.id.0.clone(), row.ts.0);
                if request.id.0.len() == 37 {
                    requests += 1;
                    ids.push((request.id.0.clone(), format!("preq_{requests:032x}")));
                }
            }
            Event::SpoolAdded { spool } if spool.id.0.len() == 38 => {
                spools += 1;
                ids.push((spool.id.0.clone(), format!("spool_{spools:032x}")));
            }
            _ => {}
        }
    }
    walk(out, t0, &ids, &filed);
}

fn walk(v: &mut Value, t0: i64, ids: &[(String, String)], filed: &HashMap<String, i64>) {
    match v {
        Value::String(s) => {
            // The stored text of an event is JSON of its own.
            if s.starts_with("{\"type\":") {
                let mut inner: Value = serde_json::from_str(s).unwrap();
                walk(&mut inner, t0, ids, filed);
                *s = serde_json::to_string(&inner).unwrap();
                return;
            }
            for (from, to) in ids {
                if s.contains(from.as_str()) {
                    *s = s.replace(from.as_str(), to);
                }
            }
        }
        Value::Array(a) => a.iter_mut().for_each(|x| walk(x, t0, ids, filed)),
        Value::Object(o) => {
            // `created` is the manager's own clock reading; it is recorded as the time of the filing row.
            if let Some(ts) = o.get("id").and_then(Value::as_str).and_then(|i| filed.get(i)).copied()
                && o.contains_key("created")
            {
                o["created"] = json!(ts);
                if o["state"] == "drafted" {
                    o["updated"] = json!(ts);
                }
            }
            for (k, x) in o.iter_mut() {
                if matches!(k.as_str(), "ts" | "at" | "created" | "updated")
                    && let Some(n) = x.as_i64()
                    && n >= t0 - 1_000_000_000
                {
                    *x = json!(n - t0 + BASE);
                } else {
                    walk(x, t0, ids, filed);
                }
            }
        }
        _ => {}
    }
}

// ---- pure functions -------------------------------------------------------------------------------------------

fn pure() -> Value {
    let now = Ts(BASE);
    let schedule: Vec<Value> = [-60_000i64, -1, 0, 1, 1000, 172_800_000 - 1, 172_800_000, 172_800_000 + 1, 360_000_000]
        .iter()
        .map(|d| {
            let r = validate_schedule_time(Ts(BASE + d), now);
            json!({"at": BASE + d, "now": BASE, "result": outcome(r)})
        })
        .collect();
    let names: Vec<Value> = [
        ("Pencil (136 mm, black PLA)", "preq_0123abcdef", None),
        ("\u{1F95A}", "preq_0123abcdef", None),
        (&"long ".repeat(40), "preq_0123abcdef", None),
        ("  Hä--Ken_2!! ", "preq_0123abcdef", None),
        ("x", "abc", None),
        ("Bracket", "preq_0123abcdef", Some("bracket-2")),
    ]
    .iter()
    .map(|(title, id, file)| {
        let r: physical_types::printing::PrintRequest = serde_json::from_value(json!({
            "id": id, "device_id": "d", "title": title, "file_name": file, "note": "", "model": null,
            "gcode": {"sha256": "a", "size": 1, "name": null, "media_type": null},
            "summary": {"weight_g": 1.0, "time_s": 1, "layers": 1, "material": "PLA", "nozzle_c": 1.0,
                        "bed_c": 1.0, "preset_family": "x"},
            "spool_id": null, "state": "approved", "created": 0, "updated": 0, "reason": null
        }))
        .unwrap();
        json!({"title": title, "id": id, "file_name": file, "printer_file": r.printer_file()})
    })
    .collect();
    use physical_types::printing::PrintRequestState::*;
    let all = [Drafted, Queued, Armed, Running, Done, Failed, Declined, Cancelled, Expired];
    let moves: Vec<Value> = all
        .iter()
        .flat_map(|a| all.iter().filter(|b| a.can_become(**b)).map(move |b| json!([a, b])))
        .collect();
    json!({"validate_schedule_time": schedule, "printer_file": names,
           "allowed_moves": moves, "terminal": all.iter().filter(|s| s.is_terminal()).collect::<Vec<_>>()})
}

fn main() {
    let out = std::path::Path::new(env!("CARGO_MANIFEST_DIR")).join("../../tests/golden/printing");
    let dir = out.join("scenarios");
    let _ = std::fs::remove_dir_all(&dir);
    std::fs::create_dir_all(&dir).unwrap();
    let rt = tokio::runtime::Builder::new_current_thread().enable_all().build().unwrap();
    let all = scenarios::all();
    let mut index = Vec::new();
    for s in &all {
        let name = s["name"].as_str().unwrap().to_owned();
        eprintln!("{name}");
        let result = rt.block_on(run(s));
        let mut text = serde_json::to_string_pretty(&result).unwrap();
        text.push('\n');
        std::fs::write(dir.join(format!("{name}.json")), text).unwrap();
        index.push(name);
    }
    let write = |name: &str, v: &Value| {
        std::fs::write(out.join(name), serde_json::to_string_pretty(v).unwrap() + "\n").unwrap()
    };
    write("index.json", &json!({"base_ms": BASE, "scenarios": index}));
    write("pure.json", &pure());
    eprintln!("{} scenarios", all.len());
}
