//! [`Cc2Printer`]: the `PrinterDevice` for one Elegoo Centauri Carbon 2.

use crate::codes::{
    COMPOSING, M_CAMERA_STREAM, M_FILE_DETAIL, M_HISTORY, M_PAUSE, M_RENDER_TIME_LAPSE, M_RESUME,
    M_START, M_STATUS, M_STOP, as_i64, map_status,
};
use crate::core::{self, ActorParams, Core, Link, Timings};
use crate::mqtt::MqttConnector;
use crate::upload::{Uploader, validate_file_name};
use async_trait::async_trait;
use bytes::Bytes;
use physical_device::{DeviceError, PrinterDevice, Result, StartOptions, TimeLapse};
use physical_types::DeviceId;
use physical_types::device::{DeviceInfo, DeviceKind, DeviceStatus, PrinterProfile, PrinterState};
use serde_json::{Value, json};
use std::fmt;
use std::sync::{Arc, Mutex, PoisonError};
use tokio::sync::broadcast;
use tokio_util::sync::{CancellationToken, DropGuard};

pub const DRIVER_ID: &str = "elegoo-cc2";
const MODEL: &str = "Elegoo Centauri Carbon 2";
const SNAPSHOT_TIMEOUT: std::time::Duration = std::time::Duration::from_secs(8);
/// How long the camera gets to come up after its stream was turned on, and how often it is asked meanwhile.
const CAMERA_START: std::time::Duration = std::time::Duration::from_secs(8);
const CAMERA_RETRY: std::time::Duration = std::time::Duration::from_millis(250);

pub(crate) fn profile() -> PrinterProfile {
    PrinterProfile {
        bed_mm: [256.0, 256.0, 256.0],
        bed_origin: [0.0, 0.0],
        nozzle_mm: 0.4,
        preset_family: "elegoo-cc2".into(),
        materials: [
            "PLA", "PETG", "ABS", "ASA", "TPU", "PLA-CF", "PETG-CF", "PA-CF",
        ]
        .into_iter()
        .map(String::from)
        .collect(),
        time_lapse: true,
    }
}

/// The `1020` start payload.
///
/// `printer_check` is the printer's full auto bed leveling before the print (about 200 s): `true` always
/// levels, `false` never does. It is always sent, because the firmware remembers a key that was left out. The
/// G-code's own part-area mesh still runs either way. `delay_video` records a time-lapse, and is always sent for the
/// same reason.
pub(crate) fn start_params(file_name: &str, opts: &StartOptions) -> Value {
    json!({
        "storage_media": "local",
        "filename": file_name,
        "config": {
            "delay_video": opts.time_lapse,
            "printer_check": opts.level_bed,
            "print_layout": "A",
            "bedlevel_force": false,
            "slot_map": [],
        },
    })
}

struct Shared {
    device_id: DeviceId,
    core: Core,
    tx: broadcast::Sender<DeviceStatus>,
    last: Mutex<Option<DeviceStatus>>,
    uploader: Arc<dyn Uploader>,
    /// One upload at a time: two interleaved sessions would corrupt each other's file.
    upload_lock: tokio::sync::Mutex<()>,
}

impl Shared {
    fn publish(&self, status: DeviceStatus) {
        *self.last.lock().unwrap_or_else(PoisonError::into_inner) = Some(status.clone());
        let _ = self.tx.send(status);
    }

    fn offline(&self, why: String) -> DeviceStatus {
        let mut s = DeviceStatus::offline(self.device_id.clone());
        s.message = Some(why);
        s
    }

    /// Ask the printer for its status, remember it and tell subscribers. An unreachable printer is `Offline`.
    async fn refresh(&self) -> Result<DeviceStatus> {
        match self.core.call(M_STATUS, json!({})).await {
            Ok(v) => {
                let s = map_status(&self.device_id, &v);
                self.publish(s.clone());
                Ok(s)
            }
            Err(DeviceError::Unreachable(why)) => {
                let s = self.offline(why);
                self.publish(s.clone());
                Ok(s)
            }
            Err(e) => Err(e),
        }
    }

    /// Run a command, then refresh so subscribers see the new state soon.
    async fn command(&self, method: u32, params: Value) -> Result<()> {
        self.core.call(method, params).await?;
        if let Err(e) = self.refresh().await {
            tracing::debug!("status refresh after method {method} failed: {e}");
        }
        Ok(())
    }

    /// Poll while connected; publish `Offline` once when the link goes down.
    async fn watch(self: Arc<Self>, poll: std::time::Duration) {
        let mut link = self.core.link();
        loop {
            let now = link.borrow_and_update().clone();
            match now {
                Link::Up => {
                    if let Err(e) = self.refresh().await {
                        tracing::debug!("status poll failed: {e}");
                    }
                    tokio::select! {
                        _ = tokio::time::sleep(poll) => {}
                        r = link.changed() => if r.is_err() { return },
                    }
                }
                Link::Down { why, .. } => {
                    self.publish(self.offline(why));
                    if link.changed().await.is_err() {
                        return;
                    }
                }
                Link::Starting => {
                    if link.changed().await.is_err() {
                        return;
                    }
                }
            }
        }
    }
}

pub struct Cc2Printer {
    info: DeviceInfo,
    profile: PrinterProfile,
    shared: Arc<Shared>,
    camera: (String, u16),
    _stop: DropGuard,
}

impl fmt::Debug for Cc2Printer {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.debug_struct("Cc2Printer")
            .field("info", &self.info)
            .finish_non_exhaustive()
    }
}

/// Everything `Cc2Printer::start` needs; the transports are the seam tests use.
pub(crate) struct Assembly {
    pub id: DeviceId,
    pub name: String,
    pub host: String,
    pub serial: Option<String>,
    pub discovery_port: u16,
    pub camera_port: u16,
    pub connector: Arc<dyn MqttConnector>,
    pub uploader: Arc<dyn Uploader>,
    pub timings: Timings,
}

impl Cc2Printer {
    /// Start the session task and the poller, and wait for the first connection (at most
    /// `timings.first_attempt_wait`).
    ///
    /// Errors: `Unreachable` when the printer does not answer (off, wrong address, still booting): the device
    /// registry keeps retrying `connect` on that. `Refused` when it answers but rejects the login (wrong access
    /// code). Once connected, a printer that drops off is not an error: it reports `Offline` and the session
    /// reconnects on its own.
    pub(crate) async fn start(a: Assembly) -> Result<Self> {
        let cancel = CancellationToken::new();
        let host = a.host.clone();
        let first_wait = a.timings.first_attempt_wait;
        let poll = a.timings.poll_interval;
        let core = core::spawn(
            ActorParams {
                connector: a.connector,
                host: a.host,
                discovery_port: a.discovery_port,
                serial: a.serial,
                timings: a.timings,
            },
            cancel.clone(),
        );
        let (tx, _) = broadcast::channel(64);
        let shared = Arc::new(Shared {
            device_id: a.id.clone(),
            core,
            tx,
            last: Mutex::new(None),
            uploader: a.uploader,
            upload_lock: tokio::sync::Mutex::new(()),
        });
        let mut link = shared.core.link();
        let watcher = shared.clone();
        let stop = cancel.clone();
        tokio::spawn(async move {
            tokio::select! {
                _ = stop.cancelled() => {}
                _ = watcher.watch(poll) => {}
            }
        });
        let _ = tokio::time::timeout(first_wait, link.wait_for(|l| *l != Link::Starting)).await;
        let first = link.borrow().clone();
        // Dropping the half-built printer on an error below cancels both tasks (the drop guard).
        let printer = Cc2Printer {
            info: DeviceInfo {
                id: a.id,
                kind: DeviceKind::Printer,
                driver: DRIVER_ID.into(),
                name: a.name,
                model: MODEL.into(),
            },
            profile: profile(),
            shared,
            camera: (host.clone(), a.camera_port),
            _stop: cancel.drop_guard(),
        };
        match first {
            Link::Up => Ok(printer),
            Link::Starting => Err(DeviceError::Unreachable(format!(
                "the printer at {host} did not connect within {first_wait:?}"
            ))),
            Link::Down { why, refused: true } => Err(DeviceError::Refused(why)),
            Link::Down {
                why,
                refused: false,
            } => Err(DeviceError::Unreachable(why)),
        }
    }
}

#[async_trait]
impl PrinterDevice for Cc2Printer {
    fn info(&self) -> &DeviceInfo {
        &self.info
    }

    fn profile(&self) -> &PrinterProfile {
        &self.profile
    }

    async fn status(&self) -> Result<DeviceStatus> {
        if self.shared.core.link().borrow().clone() == Link::Starting {
            // Not connected yet: report what we know instead of racing the first attempt.
            return Ok(self
                .shared
                .offline("still connecting to the printer".into()));
        }
        self.shared.refresh().await
    }

    fn subscribe(&self) -> broadcast::Receiver<DeviceStatus> {
        self.shared.tx.subscribe()
    }

    async fn upload(&self, file_name: &str, data: Bytes) -> Result<()> {
        validate_file_name(file_name)?;
        if data.is_empty() {
            return Err(DeviceError::Refused(
                "refusing to upload an empty file".into(),
            ));
        }
        let _one_at_a_time = self.shared.upload_lock.lock().await;
        // The upload is verified over MQTT afterwards, so do not start one that could not be checked.
        if let Link::Down { why, .. } = self.shared.core.link().borrow().clone() {
            return Err(DeviceError::Unreachable(why));
        }
        let receipt = self.shared.uploader.upload(file_name, &data).await?;
        // Verify: the printer must report the same size for the stored file.
        let detail = self
            .shared
            .core
            .call(
                M_FILE_DETAIL,
                json!({"storage_media": "local", "filename": file_name}),
            )
            .await
            .map_err(|e| match e {
                DeviceError::Unreachable(m) => DeviceError::Other(format!(
                    "the upload finished but could not be verified: {m}"
                )),
                other => other,
            })?;
        // The firmware can use floating-point JSON numbers. Never round a partial byte count to a match.
        match detail.get("size").and_then(Value::as_f64) {
            Some(size) if size == receipt.bytes as f64 => Ok(()),
            Some(size) => Err(DeviceError::Other(format!(
                "the printer stored {size} bytes of {file_name}, we sent {}",
                receipt.bytes
            ))),
            None => Err(DeviceError::Other(format!(
                "the printer did not report a size for {file_name}; the upload could not be verified"
            ))),
        }
    }

    async fn start(&self, file_name: &str, opts: StartOptions) -> Result<()> {
        validate_file_name(file_name)?;
        self.shared
            .command(M_START, start_params(file_name, &opts))
            .await
    }

    async fn snapshot(&self) -> Result<Bytes> {
        // The camera is its own HTTP service: it works whether or not the MQTT session is up.
        let (host, port) = (&self.camera.0, self.camera.1);
        let off = match crate::camera::grab_jpeg(host, port, SNAPSHOT_TIMEOUT).await {
            Err(DeviceError::Unreachable(why)) => why,
            other => return other,
        };
        // The printer closes the port while its stream is off, as it can be after a restart: turn it on, try again.
        if let Err(e) = self
            .shared
            .core
            .call(M_CAMERA_STREAM, json!({"enable": true}))
            .await
        {
            return Err(DeviceError::Unreachable(format!(
                "{off}; turning the camera on failed: {e}"
            )));
        }
        let deadline = tokio::time::Instant::now() + CAMERA_START;
        loop {
            let left = deadline.saturating_duration_since(tokio::time::Instant::now());
            match crate::camera::grab_jpeg(host, port, left).await {
                Err(DeviceError::Unreachable(why)) if left <= CAMERA_RETRY => {
                    let status = self.shared.core.call(M_STATUS, json!({})).await;
                    let connected = status
                        .ok()
                        .and_then(|s| s.pointer("/external_device/camera")?.as_bool());
                    return Err(DeviceError::Unreachable(if connected == Some(false) {
                        format!("the printer reports that no camera is connected to it ({why})")
                    } else {
                        format!("{why}, also after turning the camera on")
                    }));
                }
                Err(DeviceError::Unreachable(_)) => tokio::time::sleep(CAMERA_RETRY).await,
                other => return other,
            }
        }
    }

    // Methods and fields from Elegoo's own client and community tools; not yet tried on a real printer.
    async fn time_lapse(&self, file_name: &str) -> Result<TimeLapse> {
        validate_file_name(file_name)?;
        let core = &self.shared.core;
        let status = core.call(M_STATUS, json!({})).await?;
        if status
            .pointer("/machine_status/status")
            .and_then(as_i64)
            .is_some_and(|code| code == COMPOSING)
        {
            return Ok(TimeLapse::Rendering);
        }
        let state = map_status(&self.info.id, &status).state;
        if !matches!(state, PrinterState::Idle | PrinterState::Finished) {
            return Err(DeviceError::Refused(
                "the printer is busy; get the time-lapse when it is idle".into(),
            ));
        }
        let history = core.call(M_HISTORY, json!({})).await?;
        let Some(job) = history
            .get("history_task_list")
            .and_then(Value::as_array)
            .into_iter()
            .flatten()
            .filter(|job| job.get("task_name").and_then(Value::as_str) == Some(file_name))
            .max_by_key(|job| job.get("begin_time").and_then(as_i64))
        else {
            return Ok(TimeLapse::NotRecorded);
        };
        let url = job
            .get("time_lapse_video_url")
            .and_then(Value::as_str)
            .unwrap_or("");
        match job.get("time_lapse_video_status").and_then(as_i64) {
            None | Some(0) => Ok(TimeLapse::NotRecorded),
            // Recorded, but not yet made into a video.
            Some(1) => match core.call(M_RENDER_TIME_LAPSE, json!({"url": url})).await {
                // It may answer only when the video is done, so no answer means it is working on it.
                Ok(_) | Err(DeviceError::Unreachable(_)) => Ok(TimeLapse::Rendering),
                Err(e) => Err(e),
            },
            Some(2) => Ok(TimeLapse::Ready(
                self.shared.uploader.download_video(url).await?,
            )),
            Some(3) => Err(DeviceError::Other(
                "the printer could not make the time-lapse video".into(),
            )),
            Some(code) => Err(DeviceError::Other(format!(
                "the printer reports an unknown time-lapse state {code}"
            ))),
        }
    }

    async fn pause(&self) -> Result<()> {
        self.shared.command(M_PAUSE, json!({})).await
    }

    async fn resume(&self) -> Result<()> {
        self.shared.command(M_RESUME, json!({})).await
    }

    async fn stop(&self) -> Result<()> {
        self.shared.command(M_STOP, json!({})).await
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::testkit::{FakeCc2, FakeConnector, printing_status};
    use crate::upload::tests::{fake_http, uploader};
    use physical_types::device::PrinterState;
    use std::time::Duration;

    const SN: &str = "F012AB";

    fn fast() -> Timings {
        Timings {
            request_timeout: Duration::from_millis(300),
            poll_interval: Duration::from_millis(50),
            register_timeout: Duration::from_millis(500),
            discovery_timeout: Duration::from_millis(200),
            backoff_initial: Duration::from_millis(20),
            backoff_max: Duration::from_millis(100),
            first_attempt_wait: Duration::from_secs(2),
            suback_grace: Duration::from_millis(50),
        }
    }

    async fn printer(conn: &Arc<FakeConnector>, http_port: u16) -> Result<Cc2Printer> {
        printer_with_camera(conn, http_port, 1).await
    }

    async fn printer_with_camera(
        conn: &Arc<FakeConnector>,
        http_port: u16,
        camera_port: u16,
    ) -> Result<Cc2Printer> {
        Cc2Printer::start(Assembly {
            id: DeviceId::from("dev_cc2"),
            name: "cc2".into(),
            host: "127.0.0.1".into(),
            serial: Some(SN.into()),
            discovery_port: 1,
            camera_port,
            connector: Arc::new(conn.clone()),
            uploader: Arc::new(uploader(http_port)),
            timings: fast(),
        })
        .await
    }

    async fn setup() -> (Arc<FakeCc2>, Arc<FakeConnector>, Cc2Printer) {
        let fake = FakeCc2::new(SN);
        let conn = FakeConnector::new(fake.clone());
        let p = printer(&conn, 1).await.unwrap();
        (fake, conn, p)
    }

    /// Wait (bounded) for a subscriber to see a status matching `want`.
    async fn wait_for(
        rx: &mut broadcast::Receiver<DeviceStatus>,
        want: impl Fn(&DeviceStatus) -> bool,
    ) -> DeviceStatus {
        tokio::time::timeout(Duration::from_secs(5), async {
            loop {
                match rx.recv().await {
                    Ok(s) if want(&s) => return s,
                    Ok(_) | Err(broadcast::error::RecvError::Lagged(_)) => {}
                    Err(e) => panic!("status feed ended: {e}"),
                }
            }
        })
        .await
        .expect("status never arrived")
    }

    #[tokio::test]
    async fn connects_and_reports_idle_with_its_profile() {
        let (fake, _conn, p) = setup().await;
        let s = p.status().await.unwrap();
        assert_eq!(s.state, PrinterState::Idle);
        assert_eq!((s.nozzle_c, s.bed_c), (Some(25.0), Some(24.0)));
        assert_eq!(p.info().driver, "elegoo-cc2");
        assert_eq!(p.info().model, "Elegoo Centauri Carbon 2");
        let prof = p.profile();
        assert_eq!(prof.bed_mm, [256.0, 256.0, 256.0]);
        assert_eq!(prof.nozzle_mm, 0.4);
        assert_eq!(prof.preset_family, "elegoo-cc2");
        assert_eq!(
            prof.materials,
            [
                "PLA", "PETG", "ABS", "ASA", "TPU", "PLA-CF", "PETG-CF", "PA-CF"
            ]
        );
        assert_eq!(fake.state.lock().unwrap().registrations, 1);
    }

    const JPEG: [u8; 6] = [0xFF, 0xD8, 0xFF, 0xDB, 0xFF, 0xD9];

    /// A camera on `listener` that answers every request with one frame.
    async fn serve_camera(listener: tokio::net::TcpListener) {
        use tokio::io::{AsyncReadExt, AsyncWriteExt};
        while let Ok((mut s, _)) = listener.accept().await {
            let _ = s.read(&mut [0u8; 512]).await;
            let _ = s
                .write_all(b"HTTP/1.1 200 OK\r\n\r\nContent-Length: 6\r\n\r\n")
                .await;
            let _ = s.write_all(&JPEG).await;
        }
    }

    #[tokio::test]
    async fn a_snapshot_turns_on_a_camera_that_is_off() {
        // Port taken from the system and closed again: the camera is off until the printer is told to turn it on.
        let listener = tokio::net::TcpListener::bind("127.0.0.1:0").await.unwrap();
        let addr = listener.local_addr().unwrap();
        drop(listener);
        let fake = FakeCc2::new(SN);
        let conn = FakeConnector::new(fake.clone());
        let p = printer_with_camera(&conn, 1, addr.port()).await.unwrap();
        let told = fake.clone();
        tokio::spawn(async move {
            while told.requests_for(M_CAMERA_STREAM).is_empty() {
                tokio::time::sleep(Duration::from_millis(10)).await;
            }
            serve_camera(tokio::net::TcpListener::bind(addr).await.unwrap()).await;
        });
        assert_eq!(p.snapshot().await.unwrap().as_ref(), JPEG);
        assert_eq!(
            fake.requests_for(M_CAMERA_STREAM),
            [json!({"enable": true})]
        );
        // It is on now, so it is not told again.
        p.snapshot().await.unwrap();
        assert_eq!(fake.requests_for(M_CAMERA_STREAM).len(), 1);
    }

    #[tokio::test]
    async fn a_camera_the_printer_will_not_turn_on_is_an_error_that_says_so() {
        let (fake, _conn, p) = setup().await;
        fake.state
            .lock()
            .unwrap()
            .errors
            .insert(M_CAMERA_STREAM, 1009);
        let err = p.snapshot().await.unwrap_err().to_string();
        assert!(err.contains("turning the camera on failed"), "{err}");
    }

    #[tokio::test]
    async fn a_camera_the_printer_does_not_see_is_reported_as_not_connected() {
        let (fake, _conn, p) = setup().await;
        fake.state.lock().unwrap().status["external_device"] = json!({"camera": false});
        let err = p.snapshot().await.unwrap_err().to_string();
        assert!(err.contains("no camera is connected"), "{err}");
    }

    #[tokio::test]
    async fn the_status_feed_carries_progress() {
        let (fake, _conn, p) = setup().await;
        let mut rx = p.subscribe();
        fake.state.lock().unwrap().status = printing_status("part.gcode", 50.0);
        let s = wait_for(&mut rx, |s| s.state == PrinterState::Printing).await;
        assert_eq!(s.progress, Some(0.5));
        assert_eq!((s.layer, s.total_layers), (Some(10), Some(100)));
        assert_eq!(s.remaining_s, Some(1200));
        assert_eq!(s.job_file.as_deref(), Some("part.gcode"));
    }

    #[tokio::test]
    async fn start_sends_printer_check_explicitly() {
        let (fake, _conn, p) = setup().await;
        p.start("part.gcode", StartOptions::default())
            .await
            .unwrap();
        p.start(
            "part.gcode",
            StartOptions {
                level_bed: true,
                time_lapse: true,
            },
        )
        .await
        .unwrap();
        let sent = fake.requests_for(M_START);
        let want = |level: bool| {
            json!({"storage_media": "local", "filename": "part.gcode",
                   "config": {"delay_video": level, "printer_check": level, "print_layout": "A",
                              "bedlevel_force": false, "slot_map": []}})
        };
        assert_eq!(sent, vec![want(false), want(true)]);
    }

    #[tokio::test]
    async fn a_time_lapse_is_rendered_once_and_then_fetched() {
        let fake = FakeCc2::new(SN);
        let http = crate::upload::tests::fake_http(None, 200, 0).await;
        let p = printer(&FakeConnector::new(fake.clone()), http.port)
            .await
            .unwrap();
        let job = |begin: i64, name: &str, state: i64, url: &str| {
            json!({"task_name": name, "begin_time": begin, "time_lapse_video_status": state,
                   "time_lapse_video_url": url})
        };
        let history = |jobs: Vec<Value>| fake.state.lock().unwrap().history = jobs;
        let ask = || p.time_lapse("part.gcode");

        assert_eq!(ask().await.unwrap(), TimeLapse::NotRecorded);
        history(vec![job(1, "other.gcode", 2, "/other.mp4")]);
        assert_eq!(ask().await.unwrap(), TimeLapse::NotRecorded);
        // The latest print of this file counts, and its recording still has to be made into a video.
        history(vec![
            job(1, "part.gcode", 2, "/old.mp4"),
            job(9, "part.gcode", 1, "/new.mp4"),
            job(5, "part.gcode", 0, ""),
        ]);
        assert_eq!(ask().await.unwrap(), TimeLapse::Rendering);
        assert_eq!(
            fake.requests_for(M_RENDER_TIME_LAPSE),
            [json!({"url": "/new.mp4"})]
        );
        let composing = json!({"machine_status": {"status": COMPOSING, "sub_status": 3020}});
        let idle = std::mem::replace(&mut fake.state.lock().unwrap().status, composing);
        assert_eq!(ask().await.unwrap(), TimeLapse::Rendering);
        assert_eq!(fake.requests_for(M_RENDER_TIME_LAPSE).len(), 1);
        fake.state.lock().unwrap().status = idle;
        history(vec![job(9, "part.gcode", 2, "/new.mp4")]);
        assert_eq!(
            ask().await.unwrap(),
            TimeLapse::Ready(Bytes::from_static(b"video /new.mp4 SECRET-TOKEN"))
        );
        history(vec![job(9, "part.gcode", 3, "")]);
        assert!(ask().await.is_err());
    }

    #[tokio::test]
    async fn a_time_lapse_is_not_touched_while_the_printer_works() {
        let (fake, _conn, p) = setup().await;
        fake.state.lock().unwrap().status = printing_status("other.gcode", 10.0);
        assert!(matches!(
            p.time_lapse("part.gcode").await,
            Err(DeviceError::Refused(_))
        ));
        assert!(fake.requests_for(M_HISTORY).is_empty());
        assert!(fake.requests_for(M_RENDER_TIME_LAPSE).is_empty());
    }

    #[tokio::test]
    async fn no_answer_to_the_render_command_means_it_is_rendering() {
        let (fake, _conn, p) = setup().await;
        {
            let mut st = fake.state.lock().unwrap();
            st.history = vec![
                json!({"task_name": "part.gcode", "begin_time": 1, "time_lapse_video_status": 1,
                       "time_lapse_video_url": "/a.mp4"}),
            ];
            st.silent.insert(M_RENDER_TIME_LAPSE);
        }
        assert_eq!(
            p.time_lapse("part.gcode").await.unwrap(),
            TimeLapse::Rendering
        );
    }

    #[tokio::test]
    async fn start_refuses_a_bad_file_name_without_sending() {
        let (fake, _conn, p) = setup().await;
        assert!(matches!(
            p.start("../x.gcode", StartOptions::default()).await,
            Err(DeviceError::Refused(_))
        ));
        assert!(fake.requests_for(M_START).is_empty());
    }

    #[tokio::test]
    async fn pause_resume_stop_use_their_methods() {
        let (fake, _conn, p) = setup().await;
        p.pause().await.unwrap();
        p.resume().await.unwrap();
        p.stop().await.unwrap();
        let methods: Vec<u32> = fake
            .requests()
            .into_iter()
            .map(|(m, _)| m)
            .filter(|m| *m != M_STATUS)
            .collect();
        assert_eq!(methods, vec![M_PAUSE, M_RESUME, M_STOP]);
    }

    #[tokio::test]
    async fn an_error_code_is_refused_with_its_text() {
        let (fake, _conn, p) = setup().await;
        fake.state.lock().unwrap().errors.insert(M_START, 1026);
        let err = p
            .start("part.gcode", StartOptions::default())
            .await
            .unwrap_err();
        assert!(matches!(err, DeviceError::Refused(_)), "{err}");
        assert!(err.to_string().contains("no bed mesh"), "{err}");
        fake.state.lock().unwrap().errors.insert(M_STOP, 1010);
        assert!(
            p.stop()
                .await
                .unwrap_err()
                .to_string()
                .contains("not printing")
        );
    }

    #[tokio::test]
    async fn an_unanswered_request_times_out() {
        let (fake, _conn, p) = setup().await;
        fake.state.lock().unwrap().silent.insert(M_STOP);
        let err = p.stop().await.unwrap_err();
        assert!(matches!(err, DeviceError::Unreachable(_)), "{err}");
        assert!(err.to_string().contains("did not answer"), "{err}");
        // A status that is not answered is Offline, not an error.
        fake.state.lock().unwrap().silent.insert(M_STATUS);
        assert_eq!(p.status().await.unwrap().state, PrinterState::Offline);
    }

    #[tokio::test]
    async fn connect_to_an_off_printer_is_unreachable() {
        let conn = FakeConnector::new(FakeCc2::new(SN));
        *conn.fail.lock().unwrap() = Some((false, "connection refused".into()));
        let err = printer(&conn, 1).await.unwrap_err();
        assert!(matches!(err, DeviceError::Unreachable(_)), "{err}");
    }

    #[tokio::test]
    async fn a_rejected_login_is_refused() {
        let conn = FakeConnector::new(FakeCc2::new(SN));
        *conn.fail.lock().unwrap() = Some((true, "bad access code".into()));
        let err = printer(&conn, 1).await.unwrap_err();
        assert!(matches!(err, DeviceError::Refused(_)), "{err}");
    }

    #[tokio::test]
    async fn a_refused_registration_is_explained() {
        let fake = FakeCc2::new(SN);
        fake.state.lock().unwrap().register_error = Some("too many clients".into());
        let conn = FakeConnector::new(fake);
        let err = printer(&conn, 1).await.unwrap_err();
        assert!(matches!(err, DeviceError::Unreachable(_)), "{err}");
        assert!(err.to_string().contains("close other apps"), "{err}");
    }

    #[tokio::test]
    async fn a_dropped_printer_goes_offline_and_comes_back() {
        let (fake, conn, p) = setup().await;
        let mut rx = p.subscribe();
        *conn.fail.lock().unwrap() = Some((false, "no route to host".into()));
        conn.kill_connections();
        wait_for(&mut rx, |s| s.state == PrinterState::Offline).await;
        assert_eq!(p.status().await.unwrap().state, PrinterState::Offline);
        assert!(matches!(p.pause().await, Err(DeviceError::Unreachable(_))));

        *conn.fail.lock().unwrap() = None;
        wait_for(&mut rx, |s| s.state == PrinterState::Idle).await;
        assert_eq!(p.status().await.unwrap().state, PrinterState::Idle);
        assert_eq!(fake.state.lock().unwrap().registrations, 2);
    }

    #[tokio::test]
    async fn upload_sends_then_verifies_the_size() {
        let fake = FakeCc2::new(SN);
        let conn = FakeConnector::new(fake.clone());
        let http = fake_http(None, 200, 0).await;
        let p = printer(&conn, http.port).await.unwrap();
        let data = Bytes::from(vec![7u8; 2500]);

        fake.state
            .lock()
            .unwrap()
            .files
            .insert("part.gcode".into(), 2500);
        p.upload("part.gcode", data.clone()).await.unwrap();
        assert_eq!(*http.body.lock().unwrap(), data.to_vec());
        assert_eq!(
            fake.requests_for(M_FILE_DETAIL),
            vec![json!({"storage_media": "local", "filename": "part.gcode"})]
        );

        // The printer reporting another size is an error.
        fake.state
            .lock()
            .unwrap()
            .files
            .insert("short.gcode".into(), 100);
        let err = p.upload("short.gcode", data.clone()).await.unwrap_err();
        assert!(err.to_string().contains("stored 100 bytes"), "{err}");

        // A successful method reply without a usable byte count is not verification.
        for detail in [
            json!({}),
            json!({"size": "unknown"}),
            json!({"size": 2499.8}),
        ] {
            fake.state.lock().unwrap().file_detail = Some(detail);
            assert!(p.upload("part.gcode", data.clone()).await.is_err());
        }
    }

    #[tokio::test]
    async fn upload_refuses_empty_files_and_offline_printers_before_sending() {
        let fake = FakeCc2::new(SN);
        let conn = FakeConnector::new(fake.clone());
        let http = fake_http(None, 200, 0).await;
        let p = printer(&conn, http.port).await.unwrap();
        assert!(matches!(
            p.upload("a.gcode", Bytes::new()).await,
            Err(DeviceError::Refused(_))
        ));

        let mut rx = p.subscribe();
        *conn.fail.lock().unwrap() = Some((false, "gone".into()));
        conn.kill_connections();
        wait_for(&mut rx, |s| s.state == PrinterState::Offline).await;
        assert!(matches!(
            p.upload("a.gcode", Bytes::from_static(b"G28\n")).await,
            Err(DeviceError::Unreachable(_))
        ));
        assert!(http.seen.lock().unwrap().is_empty(), "nothing was sent");
    }
}
