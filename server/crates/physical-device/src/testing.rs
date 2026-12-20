//! A deterministic fake printer for tests (this crate's and other crates').
//!
//! Time is manual: nothing moves until the test calls [`FakePrinter::advance`] (or switches on the optional
//! auto-tick). A print runs `Idle -> Preparing -> Printing -> Finished`:
//!
//! - `start` moves Idle/Finished to `Preparing` at once.
//! - each tick in `Preparing` heats the nozzle and bed; after `prepare_ticks` ticks the state is `Printing`.
//! - each tick in `Printing` advances progress by `1 / print_ticks` (layers and remaining time follow);
//!   after `print_ticks` ticks the state is `Finished` with progress 1.0.
//! - every tick that changes the status is broadcast on [`PrinterDevice::subscribe`]; so is every other change.
//!
//! ```ignore
//! let printer = FakePrinter::new("dev_test", "Test printer");
//! printer.upload("part.gcode", data).await?;
//! printer.start("part.gcode", StartOptions::default()).await?;
//! printer.advance(3);                       // heated, now printing
//! assert_eq!(printer.status().await?.state, PrinterState::Printing);
//! printer.fail("filament runout");          // or advance(100) to finish
//! ```
//!
//! To reach the printer a [`DeviceRegistry`](crate::DeviceRegistry) built, register a [`FakeDriver`] and ask it:
//! `driver.printer(&id)`.

use crate::util::{AbortOnDrop, lock};
use crate::{DeviceDriver, DeviceError, PrinterDevice, Result, StartOptions};
use async_trait::async_trait;
use bytes::Bytes;
use physical_types::device::{DeviceInfo, DeviceKind, DeviceStatus, PrinterProfile, PrinterState};
use physical_types::{DeviceId, Ts};
use serde::Deserialize;
use std::collections::HashMap;
use std::sync::atomic::{AtomicBool, AtomicUsize, Ordering};
use std::sync::{Arc, Mutex, Weak};
use std::time::Duration;
use tokio::sync::broadcast;

const AMBIENT_C: f32 = 25.0;

/// How a [`FakePrinter`] looks and how long its phases take. Every field is optional in JSON.
#[derive(Clone, Debug, Deserialize)]
#[serde(default)]
pub struct FakeConfig {
    pub model: String,
    pub bed_mm: [f32; 3],
    pub nozzle_mm: f32,
    pub preset_family: String,
    pub materials: Vec<String>,
    /// Ticks spent heating before printing. 0 behaves like 1.
    pub prepare_ticks: u32,
    /// Ticks from the first printed layer to Finished. 0 behaves like 1.
    pub print_ticks: u32,
    pub total_layers: u32,
    /// Remaining time shown per tick left.
    pub seconds_per_tick: u32,
    pub nozzle_target_c: f32,
    pub bed_target_c: f32,
    /// If set, the printer ticks by itself at this period (milliseconds). Off by default.
    pub auto_tick_ms: Option<u64>,
}

impl Default for FakeConfig {
    fn default() -> Self {
        Self {
            model: "Fake Printer".into(),
            bed_mm: [256.0, 256.0, 256.0],
            nozzle_mm: 0.4,
            preset_family: "fake".into(),
            materials: vec!["PLA".into(), "PETG".into()],
            prepare_ticks: 2,
            print_ticks: 10,
            total_layers: 100,
            seconds_per_tick: 60,
            nozzle_target_c: 220.0,
            bed_target_c: 60.0,
            auto_tick_ms: None,
        }
    }
}

/// The operations a test can make fail once with [`FakePrinter::inject_error`].
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum FakeOp {
    Status,
    Upload,
    Start,
    Pause,
    Resume,
    Stop,
}

/// One `start` the printer received.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct StartRecord {
    pub file: String,
    pub level_bed: bool,
}

struct Inner {
    status: DeviceStatus,
    files: HashMap<String, Bytes>,
    uploads: Vec<String>,
    started: Vec<StartRecord>,
    commands: Vec<String>,
    injected: Vec<(FakeOp, DeviceError)>,
    prepare_done: u32,
    print_done: u32,
    auto_tick: Option<AbortOnDrop>,
}

/// A fake printer implementing [`PrinterDevice`]. Create with [`FakePrinter::new`]; it is an `Arc` so it can be
/// handed to code as `Arc<dyn PrinterDevice>` while the test keeps the concrete handle.
pub struct FakePrinter {
    info: DeviceInfo,
    profile: PrinterProfile,
    cfg: FakeConfig,
    tx: broadcast::Sender<DeviceStatus>,
    inner: Mutex<Inner>,
}

impl FakePrinter {
    pub fn new(id: impl Into<DeviceId>, name: impl Into<String>) -> Arc<Self> {
        Self::with_config(id, name, FakeConfig::default())
    }

    pub fn with_config(
        id: impl Into<DeviceId>,
        name: impl Into<String>,
        cfg: FakeConfig,
    ) -> Arc<Self> {
        let id = id.into();
        let (tx, _) = broadcast::channel(1024);
        let mut status = DeviceStatus::offline(id.clone());
        status.state = PrinterState::Idle;
        status.nozzle_c = Some(AMBIENT_C);
        status.bed_c = Some(AMBIENT_C);
        let printer = Arc::new(Self {
            info: DeviceInfo {
                id,
                kind: DeviceKind::Printer,
                driver: FakeDriver::ID.into(),
                name: name.into(),
                model: cfg.model.clone(),
            },
            profile: PrinterProfile {
                bed_mm: cfg.bed_mm,
                bed_origin: [0.0, 0.0],
                nozzle_mm: cfg.nozzle_mm,
                preset_family: cfg.preset_family.clone(),
                materials: cfg.materials.clone(),
                time_lapse: false,
            },
            tx,
            inner: Mutex::new(Inner {
                status,
                files: HashMap::new(),
                uploads: Vec::new(),
                started: Vec::new(),
                commands: Vec::new(),
                injected: Vec::new(),
                prepare_done: 0,
                print_done: 0,
                auto_tick: None,
            }),
            cfg,
        });
        if let Some(ms) = printer.cfg.auto_tick_ms {
            printer.set_auto_tick(Some(Duration::from_millis(ms)));
        }
        printer
    }

    // ---- driving it from a test ----

    /// Moves time forward by `n` ticks (see the module docs). Ticks do nothing unless a job is preparing or
    /// printing.
    pub fn advance(&self, n: u32) {
        for _ in 0..n {
            let mut g = lock(&self.inner);
            if self.tick(&mut g) {
                self.publish(&mut g);
            }
        }
    }

    /// Ticks until the job ends or `max_ticks` pass; returns how many ticks ran.
    pub fn run_to_completion(&self, max_ticks: u32) -> u32 {
        let mut ran = 0;
        while ran < max_ticks {
            {
                let g = lock(&self.inner);
                if !matches!(
                    g.status.state,
                    PrinterState::Preparing | PrinterState::Printing
                ) {
                    break;
                }
            }
            self.advance(1);
            ran += 1;
        }
        ran
    }

    /// The printer reports an error with this message (a job in progress is lost).
    pub fn fail(&self, message: impl Into<String>) {
        let mut g = lock(&self.inner);
        g.status.state = PrinterState::Error;
        g.status.message = Some(message.into());
        g.status.remaining_s = None;
        g.prepare_done = 0;
        g.print_done = 0;
        self.publish(&mut g);
    }

    /// Forces the state, as if something outside the server happened (the person pressed a button, the
    /// network dropped). `Idle` and `Offline` clear the job; `Printing`, `Preparing` and `Paused` start a
    /// job at progress 0 if none is running. The message is cleared except for `Error`.
    pub fn set_state(&self, state: PrinterState) {
        let mut g = lock(&self.inner);
        g.status.state = state;
        match state {
            PrinterState::Idle | PrinterState::Offline => self.clear_job(&mut g),
            PrinterState::Printing | PrinterState::Preparing | PrinterState::Paused
                if g.status.progress.is_none() =>
            {
                g.status.progress = Some(0.0);
                g.status.layer = Some(0);
                g.status.total_layers = Some(self.cfg.total_layers);
            }
            _ => {}
        }
        g.status.message = (state == PrinterState::Error).then(|| "error".to_string());
        self.publish(&mut g);
    }

    /// Makes the next call of `op` fail with `error` (once).
    pub fn inject_error(&self, op: FakeOp, error: DeviceError) {
        lock(&self.inner).injected.push((op, error));
    }

    /// Ticks by itself every `period`, or stops doing so with `None`. Needs a running tokio runtime.
    pub fn set_auto_tick(self: &Arc<Self>, period: Option<Duration>) {
        let task = period.map(|period| {
            let weak: Weak<FakePrinter> = Arc::downgrade(self);
            AbortOnDrop(tokio::spawn(async move {
                let mut timer = tokio::time::interval(period);
                timer.tick().await;
                loop {
                    timer.tick().await;
                    let Some(printer) = weak.upgrade() else {
                        return;
                    };
                    printer.advance(1);
                }
            }))
        });
        lock(&self.inner).auto_tick = task;
    }

    // ---- inspecting it from a test ----

    /// Names of uploaded files, in upload order (a file uploaded twice appears twice).
    pub fn uploaded_files(&self) -> Vec<String> {
        lock(&self.inner).uploads.clone()
    }

    /// The bytes of the latest upload under `name`.
    pub fn file_contents(&self, name: &str) -> Option<Bytes> {
        lock(&self.inner).files.get(name).cloned()
    }

    /// Names passed to `start`, in order.
    pub fn started_files(&self) -> Vec<String> {
        lock(&self.inner)
            .started
            .iter()
            .map(|s| s.file.clone())
            .collect()
    }

    pub fn start_records(&self) -> Vec<StartRecord> {
        lock(&self.inner).started.clone()
    }

    /// Every accepted command as text: `upload <name>`, `start <name>`, `pause`, `resume`, `stop`.
    pub fn commands(&self) -> Vec<String> {
        lock(&self.inner).commands.clone()
    }

    /// The current status without going through the async trait.
    pub fn current_status(&self) -> DeviceStatus {
        lock(&self.inner).status.clone()
    }

    // ---- internals ----

    fn publish(&self, g: &mut Inner) {
        g.status.ts = Ts::now();
        let _ = self.tx.send(g.status.clone());
    }

    fn clear_job(&self, g: &mut Inner) {
        g.status.progress = None;
        g.status.layer = None;
        g.status.total_layers = None;
        g.status.remaining_s = None;
        g.status.job_file = None;
        g.prepare_done = 0;
        g.print_done = 0;
    }

    /// One tick; true if the status changed.
    fn tick(&self, g: &mut Inner) -> bool {
        let prepare = self.cfg.prepare_ticks.max(1);
        let print = self.cfg.print_ticks.max(1);
        match g.status.state {
            PrinterState::Preparing => {
                g.prepare_done += 1;
                let f = (g.prepare_done as f32 / prepare as f32).min(1.0);
                g.status.nozzle_c = Some(AMBIENT_C + (self.cfg.nozzle_target_c - AMBIENT_C) * f);
                g.status.bed_c = Some(AMBIENT_C + (self.cfg.bed_target_c - AMBIENT_C) * f);
                if g.prepare_done >= prepare {
                    g.status.state = PrinterState::Printing;
                    g.status.progress = Some(0.0);
                    g.status.layer = Some(1);
                    g.status.remaining_s = Some(print * self.cfg.seconds_per_tick);
                }
                true
            }
            PrinterState::Printing => {
                g.print_done += 1;
                let progress = (g.print_done as f32 / print as f32).min(1.0);
                g.status.progress = Some(progress);
                let total = self.cfg.total_layers;
                g.status.layer =
                    Some(((progress * total as f32).ceil() as u32).clamp(1.min(total), total));
                g.status.remaining_s =
                    Some(print.saturating_sub(g.print_done) * self.cfg.seconds_per_tick);
                if g.print_done >= print {
                    g.status.state = PrinterState::Finished;
                    g.status.progress = Some(1.0);
                    g.status.layer = Some(total);
                    g.status.remaining_s = Some(0);
                    g.status.nozzle_c = Some(AMBIENT_C);
                    g.status.bed_c = Some(AMBIENT_C);
                }
                true
            }
            _ => false,
        }
    }

    /// Common gate for commands: injected error first, then offline.
    fn gate(&self, g: &mut Inner, op: FakeOp) -> Result<()> {
        if let Some(pos) = g.injected.iter().position(|(o, _)| *o == op) {
            return Err(g.injected.remove(pos).1);
        }
        if g.status.state == PrinterState::Offline && op != FakeOp::Status {
            return Err(DeviceError::Unreachable("fake printer is offline".into()));
        }
        Ok(())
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

    async fn status(&self) -> Result<DeviceStatus> {
        let mut g = lock(&self.inner);
        self.gate(&mut g, FakeOp::Status)?;
        Ok(g.status.clone())
    }

    fn subscribe(&self) -> broadcast::Receiver<DeviceStatus> {
        self.tx.subscribe()
    }

    async fn upload(&self, file_name: &str, data: Bytes) -> Result<()> {
        let mut g = lock(&self.inner);
        self.gate(&mut g, FakeOp::Upload)?;
        g.commands.push(format!("upload {file_name}"));
        g.uploads.push(file_name.to_string());
        g.files.insert(file_name.to_string(), data);
        Ok(())
    }

    async fn start(&self, file_name: &str, opts: StartOptions) -> Result<()> {
        let mut g = lock(&self.inner);
        self.gate(&mut g, FakeOp::Start)?;
        if !g.files.contains_key(file_name) {
            return Err(DeviceError::Refused(format!(
                "`{file_name}` was not uploaded to the printer"
            )));
        }
        if !g.status.accepts_job() {
            return Err(DeviceError::Refused(format!(
                "printer is {:?}, not ready for a job",
                g.status.state
            )));
        }
        g.commands.push(format!("start {file_name}"));
        g.started.push(StartRecord {
            file: file_name.to_string(),
            level_bed: opts.level_bed,
        });
        g.prepare_done = 0;
        g.print_done = 0;
        g.status.state = PrinterState::Preparing;
        g.status.job_file = Some(file_name.to_string());
        g.status.progress = Some(0.0);
        g.status.layer = Some(0);
        g.status.total_layers = Some(self.cfg.total_layers);
        g.status.remaining_s = Some(
            (self.cfg.prepare_ticks.max(1) + self.cfg.print_ticks.max(1))
                * self.cfg.seconds_per_tick,
        );
        g.status.message = None;
        self.publish(&mut g);
        Ok(())
    }

    async fn pause(&self) -> Result<()> {
        let mut g = lock(&self.inner);
        self.gate(&mut g, FakeOp::Pause)?;
        if g.status.state != PrinterState::Printing {
            return Err(DeviceError::Refused("nothing is printing".into()));
        }
        g.commands.push("pause".into());
        g.status.state = PrinterState::Paused;
        self.publish(&mut g);
        Ok(())
    }

    async fn resume(&self) -> Result<()> {
        let mut g = lock(&self.inner);
        self.gate(&mut g, FakeOp::Resume)?;
        if g.status.state != PrinterState::Paused {
            return Err(DeviceError::Refused("nothing is paused".into()));
        }
        g.commands.push("resume".into());
        g.status.state = PrinterState::Printing;
        self.publish(&mut g);
        Ok(())
    }

    async fn stop(&self) -> Result<()> {
        let mut g = lock(&self.inner);
        self.gate(&mut g, FakeOp::Stop)?;
        if !matches!(
            g.status.state,
            PrinterState::Preparing | PrinterState::Printing | PrinterState::Paused
        ) {
            return Err(DeviceError::Refused("no job to stop".into()));
        }
        g.commands.push("stop".into());
        g.status.state = PrinterState::Idle;
        self.clear_job(&mut g);
        g.status.nozzle_c = Some(AMBIENT_C);
        g.status.bed_c = Some(AMBIENT_C);
        g.status.message = Some("stopped".into());
        self.publish(&mut g);
        Ok(())
    }
}

/// The driver `fake`: builds [`FakePrinter`]s from a JSON [`FakeConfig`] and remembers them so tests can reach
/// the concrete printer behind a registry's `Arc<dyn PrinterDevice>`.
///
/// Extra config key `"unreachable": true` makes `connect` fail (see also [`set_reachable`](Self::set_reachable)).
pub struct FakeDriver {
    reachable: AtomicBool,
    attempts: AtomicUsize,
    printers: Mutex<Vec<Arc<FakePrinter>>>,
}

impl FakeDriver {
    pub const ID: &'static str = "fake";

    pub fn new() -> Arc<Self> {
        Arc::new(Self {
            reachable: AtomicBool::new(true),
            attempts: AtomicUsize::new(0),
            printers: Mutex::new(Vec::new()),
        })
    }

    /// While false, `connect` fails with `Unreachable` (the printer is "switched off").
    pub fn set_reachable(&self, reachable: bool) {
        self.reachable.store(reachable, Ordering::SeqCst);
    }

    /// How many times `connect` was called, successful or not.
    pub fn connect_attempts(&self) -> usize {
        self.attempts.load(Ordering::SeqCst)
    }

    /// The printer created for this device id.
    pub fn printer(&self, id: &DeviceId) -> Option<Arc<FakePrinter>> {
        lock(&self.printers)
            .iter()
            .find(|p| p.info.id == *id)
            .cloned()
    }

    /// Every printer created so far, in order.
    pub fn printers(&self) -> Vec<Arc<FakePrinter>> {
        lock(&self.printers).clone()
    }
}

#[derive(Default, Deserialize)]
#[serde(default)]
struct DriverConfig {
    #[serde(flatten)]
    printer: FakeConfig,
    unreachable: bool,
}

#[async_trait]
impl DeviceDriver for FakeDriver {
    fn id(&self) -> &str {
        Self::ID
    }

    async fn connect(
        &self,
        id: DeviceId,
        name: String,
        config: serde_json::Value,
    ) -> Result<Arc<dyn PrinterDevice>> {
        self.attempts.fetch_add(1, Ordering::SeqCst);
        let cfg: DriverConfig = if config.is_null() {
            DriverConfig::default()
        } else {
            serde_json::from_value(config)
                .map_err(|e| DeviceError::Refused(format!("bad fake printer config: {e}")))?
        };
        if cfg.unreachable || !self.reachable.load(Ordering::SeqCst) {
            return Err(DeviceError::Unreachable(
                "fake printer is switched off".into(),
            ));
        }
        let printer = FakePrinter::with_config(id, name, cfg.printer);
        lock(&self.printers).push(printer.clone());
        Ok(printer)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn gcode() -> Bytes {
        Bytes::from_static(b"G28\nG1 X1\n")
    }

    async fn uploaded(printer: &FakePrinter) {
        printer.upload("part.gcode", gcode()).await.unwrap();
    }

    #[tokio::test]
    async fn refuses_start_without_upload() {
        let p = FakePrinter::new("dev_t", "T");
        let err = p
            .start("part.gcode", StartOptions::default())
            .await
            .unwrap_err();
        assert!(matches!(err, DeviceError::Refused(_)), "{err:?}");
        assert!(p.started_files().is_empty());
        assert_eq!(p.status().await.unwrap().state, PrinterState::Idle);
    }

    #[tokio::test]
    async fn runs_a_job_to_the_end() {
        let cfg = FakeConfig {
            prepare_ticks: 2,
            print_ticks: 4,
            total_layers: 8,
            ..Default::default()
        };
        let p = FakePrinter::with_config("dev_t", "T", cfg);
        let mut rx = p.subscribe();
        uploaded(&p).await;
        assert_eq!(p.uploaded_files(), ["part.gcode"]);
        assert_eq!(p.file_contents("part.gcode").unwrap(), gcode());

        p.start(
            "part.gcode",
            StartOptions {
                level_bed: true,
                ..Default::default()
            },
        )
        .await
        .unwrap();
        let s = p.status().await.unwrap();
        assert_eq!(s.state, PrinterState::Preparing);
        assert_eq!(s.job_file.as_deref(), Some("part.gcode"));
        assert!(p.start_records()[0].level_bed);

        p.advance(1);
        let s = p.status().await.unwrap();
        assert_eq!(s.state, PrinterState::Preparing);
        assert!(s.nozzle_c.unwrap() > 25.0 && s.nozzle_c.unwrap() < 220.0);
        p.advance(1);
        let s = p.status().await.unwrap();
        assert_eq!(s.state, PrinterState::Printing);
        assert_eq!(s.nozzle_c, Some(220.0));
        assert_eq!(s.progress, Some(0.0));

        p.advance(2);
        let s = p.status().await.unwrap();
        assert_eq!(s.progress, Some(0.5));
        assert_eq!(s.layer, Some(4));
        assert_eq!(s.total_layers, Some(8));
        assert_eq!(s.remaining_s, Some(2 * 60));

        p.advance(2);
        let s = p.status().await.unwrap();
        assert_eq!(s.state, PrinterState::Finished);
        assert_eq!(s.progress, Some(1.0));
        assert_eq!(s.layer, Some(8));
        assert!(s.accepts_job());

        // start, 2 prepare ticks, 4 print ticks: seven broadcasts, the last being Finished.
        let mut seen = Vec::new();
        while let Ok(s) = rx.try_recv() {
            seen.push(s.state);
        }
        assert_eq!(seen.len(), 7, "{seen:?}");
        assert_eq!(seen.first(), Some(&PrinterState::Preparing));
        assert_eq!(seen.last(), Some(&PrinterState::Finished));
        // ticking a finished printer changes nothing and broadcasts nothing
        p.advance(5);
        assert!(rx.try_recv().is_err());
    }

    #[tokio::test]
    async fn pause_resume_stop_and_busy() {
        let p = FakePrinter::new("dev_t", "T");
        uploaded(&p).await;
        assert!(matches!(p.pause().await, Err(DeviceError::Refused(_))));
        p.start("part.gcode", StartOptions::default())
            .await
            .unwrap();
        assert!(matches!(
            p.start("part.gcode", StartOptions::default()).await,
            Err(DeviceError::Refused(_))
        ));
        p.advance(2);
        p.pause().await.unwrap();
        let paused = p.status().await.unwrap();
        assert_eq!(paused.state, PrinterState::Paused);
        p.advance(3); // paused: no progress
        assert_eq!(p.status().await.unwrap().progress, paused.progress);
        p.resume().await.unwrap();
        assert_eq!(p.status().await.unwrap().state, PrinterState::Printing);
        p.stop().await.unwrap();
        let s = p.status().await.unwrap();
        assert_eq!(s.state, PrinterState::Idle);
        assert_eq!(s.job_file, None);
        assert_eq!(
            p.commands(),
            [
                "upload part.gcode",
                "start part.gcode",
                "pause",
                "resume",
                "stop"
            ]
        );
    }

    #[tokio::test]
    async fn fail_and_set_state() {
        let p = FakePrinter::new("dev_t", "T");
        uploaded(&p).await;
        p.start("part.gcode", StartOptions::default())
            .await
            .unwrap();
        p.advance(3);
        p.fail("filament runout");
        let s = p.status().await.unwrap();
        assert_eq!(s.state, PrinterState::Error);
        assert_eq!(s.message.as_deref(), Some("filament runout"));
        assert!(
            p.start("part.gcode", StartOptions::default())
                .await
                .is_err(),
            "an errored printer takes no job"
        );

        p.set_state(PrinterState::Idle);
        assert_eq!(p.status().await.unwrap().state, PrinterState::Idle);
        p.set_state(PrinterState::Offline);
        assert_eq!(p.status().await.unwrap().state, PrinterState::Offline);
        assert!(matches!(
            p.upload("x.gcode", gcode()).await,
            Err(DeviceError::Unreachable(_))
        ));
        p.set_state(PrinterState::Printing);
        let s = p.status().await.unwrap();
        assert_eq!(s.progress, Some(0.0));
    }

    #[tokio::test]
    async fn injected_errors_fire_once() {
        let p = FakePrinter::new("dev_t", "T");
        p.inject_error(FakeOp::Upload, DeviceError::Other("disk full".into()));
        assert!(p.upload("a.gcode", gcode()).await.is_err());
        p.upload("a.gcode", gcode()).await.unwrap();
        assert_eq!(p.uploaded_files(), ["a.gcode"]);
    }

    #[tokio::test]
    async fn auto_tick_runs_a_job() {
        let cfg = FakeConfig {
            prepare_ticks: 1,
            print_ticks: 2,
            auto_tick_ms: Some(5),
            ..Default::default()
        };
        let p = FakePrinter::with_config("dev_t", "T", cfg);
        uploaded(&p).await;
        let mut rx = p.subscribe();
        p.start("part.gcode", StartOptions::default())
            .await
            .unwrap();
        let finished = tokio::time::timeout(Duration::from_secs(5), async {
            loop {
                if rx.recv().await.unwrap().state == PrinterState::Finished {
                    break;
                }
            }
        })
        .await;
        assert!(finished.is_ok(), "auto tick should finish the job");
    }

    #[tokio::test]
    async fn driver_builds_printers_from_json() {
        let driver = FakeDriver::new();
        let id = DeviceId::from("dev_a");
        let dev = driver
            .connect(
                id.clone(),
                "A".into(),
                serde_json::json!({"model": "Odd One", "bed_mm": [100, 100, 80], "print_ticks": 3}),
            )
            .await
            .unwrap();
        assert_eq!(dev.info().model, "Odd One");
        assert_eq!(dev.profile().bed_mm, [100.0, 100.0, 80.0]);
        assert!(driver.printer(&id).is_some());

        driver.set_reachable(false);
        assert!(matches!(
            driver
                .connect("dev_b".into(), "B".into(), serde_json::Value::Null)
                .await,
            Err(DeviceError::Unreachable(_))
        ));
        driver.set_reachable(true);
        assert!(matches!(
            driver
                .connect(
                    "dev_c".into(),
                    "C".into(),
                    serde_json::json!({"unreachable": true})
                )
                .await,
            Err(DeviceError::Unreachable(_))
        ));
        assert!(matches!(
            driver
                .connect(
                    "dev_d".into(),
                    "D".into(),
                    serde_json::json!({"bed_mm": "big"})
                )
                .await,
            Err(DeviceError::Refused(_))
        ));
        assert_eq!(driver.connect_attempts(), 4);
    }
}
