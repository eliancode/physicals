//! Spawns the example plugin (`examples/mock_printer_plugin.rs`) and drives it through the real driver.

use bytes::Bytes;
use physical_device::{
    DeviceDriver, DeviceError, DeviceLookup, DeviceRegistry, PluginConfig, PluginDriver,
    PrinterDevice, StartOptions,
};
use physical_types::DeviceId;
use physical_types::device::{DeviceStatus, PrinterState};
use serde_json::json;
use std::path::PathBuf;
use std::sync::Arc;
use std::time::{Duration, Instant};

/// `target/<profile>/examples/mock_printer_plugin`, next to the test's own `deps/` directory. `cargo test`
/// builds the examples first.
fn example_path() -> PathBuf {
    let exe = std::env::current_exe().expect("test exe path");
    let profile_dir = exe.parent().and_then(|p| p.parent()).expect("profile dir");
    let path = profile_dir.join("examples").join("mock_printer_plugin");
    assert!(
        path.exists(),
        "example plugin not built at {}; run `cargo build -p physical-device --example mock_printer_plugin`",
        path.display()
    );
    path
}

fn config(id: &str) -> PluginConfig {
    let mut c = PluginConfig::new(id, vec![example_path().to_string_lossy().into_owned()]);
    c.restart_backoff_ms = 20;
    c.restart_backoff_max_ms = 100;
    c.call_timeout_ms = 5_000;
    c
}

async fn connect(cfg: PluginConfig, device_config: serde_json::Value) -> Arc<dyn PrinterDevice> {
    PluginDriver::new(cfg)
        .unwrap()
        .connect("dev_p".into(), "Plugin printer".into(), device_config)
        .await
        .expect("connect")
}

fn pid_of(status: &DeviceStatus) -> u32 {
    let message = status.message.as_deref().unwrap_or("");
    let rest = message.strip_prefix("pid=").expect("pid in message");
    rest.split(' ').next().unwrap().parse().unwrap()
}

async fn eventually<F, Fut>(what: &str, mut check: F)
where
    F: FnMut() -> Fut,
    Fut: std::future::Future<Output = bool>,
{
    let deadline = Instant::now() + Duration::from_secs(10);
    while Instant::now() < deadline {
        if check().await {
            return;
        }
        tokio::time::sleep(Duration::from_millis(10)).await;
    }
    panic!("timed out waiting for: {what}");
}

#[tokio::test]
async fn full_lifecycle_through_a_plugin() {
    let mut cfg = config("mock");
    cfg.inline_upload_max_bytes = 64;
    let dev = connect(cfg, json!({})).await;
    assert_eq!(dev.info().model, "Mock Printer");
    assert_eq!(dev.info().driver, "mock");
    assert_eq!(dev.profile().bed_mm, [180.0, 180.0, 150.0]);
    assert_eq!(dev.status().await.unwrap().state, PrinterState::Idle);

    // starting a file that was never uploaded is refused by the plugin, and the kind survives the wire
    let err = dev
        .start("a.gcode", StartOptions::default())
        .await
        .unwrap_err();
    assert!(matches!(err, DeviceError::Refused(_)), "{err:?}");

    // small: inline base64
    dev.upload("a.gcode", Bytes::from(vec![b'x'; 40]))
        .await
        .unwrap();
    let message = dev.status().await.unwrap().message.unwrap();
    assert!(
        message.contains("a.gcode via inline (40 bytes)"),
        "{message}"
    );

    // big: through a temp file
    let big = Bytes::from(vec![b'g'; 1_000_000]);
    dev.upload("big.gcode", big).await.unwrap();
    let message = dev.status().await.unwrap().message.unwrap();
    assert!(
        message.contains("big.gcode via path (1000000 bytes)"),
        "{message}"
    );

    // the temp file is gone after the call
    let leftovers = std::fs::read_dir(std::env::temp_dir())
        .unwrap()
        .filter_map(|e| e.ok())
        .filter(|e| {
            e.file_name()
                .to_string_lossy()
                .starts_with("physical-upload-")
        })
        .count();
    assert_eq!(leftovers, 0, "temp upload files must be cleaned up");

    // events pushed by the plugin arrive on subscribe()
    let mut rx = dev.subscribe();
    dev.start(
        "a.gcode",
        StartOptions {
            level_bed: true,
            ..Default::default()
        },
    )
    .await
    .unwrap();
    let event = tokio::time::timeout(Duration::from_secs(5), rx.recv())
        .await
        .expect("event in time")
        .unwrap();
    assert_eq!(event.state, PrinterState::Printing);
    assert_eq!(event.job_file.as_deref(), Some("a.gcode"));
    assert_eq!(event.device_id, DeviceId::from("dev_p"));

    dev.pause().await.unwrap();
    assert_eq!(dev.status().await.unwrap().state, PrinterState::Paused);
    dev.resume().await.unwrap();
    dev.stop().await.unwrap();
    assert_eq!(dev.status().await.unwrap().state, PrinterState::Idle);
    assert!(matches!(dev.pause().await, Err(DeviceError::Refused(_))));
}

#[tokio::test]
async fn refuses_file_names_with_paths() {
    let dev = connect(config("mock"), json!({})).await;
    for bad in ["", "../x.gcode", "a/b.gcode", "..", "a\\b"] {
        let err = dev.upload(bad, Bytes::from_static(b"x")).await.unwrap_err();
        assert!(matches!(err, DeviceError::Refused(_)), "{bad:?}: {err:?}");
    }
}

#[tokio::test]
async fn survives_a_crash_and_restarts_the_plugin() {
    let dev = connect(config("mock"), json!({"crash_on_upload": "boom.gcode"})).await;
    let before = pid_of(&dev.status().await.unwrap());

    // the plugin dies mid-call: the call fails, it does not hang
    let err = dev
        .upload("boom.gcode", Bytes::from_static(b"x"))
        .await
        .unwrap_err();
    assert!(matches!(err, DeviceError::Unreachable(_)), "{err:?}");

    // it is restarted (new process) and works again, with its device config
    eventually("plugin restarted", || async {
        match dev.status().await {
            Ok(s) if s.state == PrinterState::Idle => pid_of(&s) != before,
            _ => false,
        }
    })
    .await;
    dev.upload("ok.gcode", Bytes::from_static(b"x"))
        .await
        .unwrap();
    // and the restarted plugin got the same device config (it crashes on boom.gcode again)
    assert!(
        dev.upload("boom.gcode", Bytes::from_static(b"x"))
            .await
            .is_err()
    );
    eventually("second restart", || async {
        matches!(dev.status().await, Ok(s) if s.state == PrinterState::Idle)
    })
    .await;
}

#[tokio::test]
async fn reports_offline_while_the_plugin_is_down() {
    let mut cfg = config("mock");
    cfg.restart_backoff_ms = 400;
    cfg.restart_backoff_max_ms = 400;
    let dev = connect(cfg, json!({"crash_on_upload": "boom.gcode"})).await;
    let mut rx = dev.subscribe();
    let _ = dev.upload("boom.gcode", Bytes::from_static(b"x")).await;

    let offline = tokio::time::timeout(Duration::from_secs(5), async {
        loop {
            let s = rx.recv().await.unwrap();
            if s.state == PrinterState::Offline {
                break s;
            }
        }
    })
    .await
    .expect("offline broadcast");
    assert_eq!(offline.device_id, DeviceId::from("dev_p"));
    // a status call during the backoff is Ok(Offline), commands are Unreachable
    assert_eq!(dev.status().await.unwrap().state, PrinterState::Offline);
    assert!(matches!(
        dev.upload("a.gcode", Bytes::from_static(b"x")).await,
        Err(DeviceError::Unreachable(_))
    ));
    // and the restart is announced
    let back = tokio::time::timeout(Duration::from_secs(5), async {
        loop {
            let s = rx.recv().await.unwrap();
            if s.state == PrinterState::Idle {
                break s;
            }
        }
    })
    .await
    .expect("back online broadcast");
    assert_eq!(back.state, PrinterState::Idle);
}

#[tokio::test]
async fn a_hung_plugin_times_out_and_is_replaced() {
    let mut cfg = config("mock");
    cfg.upload_timeout_ms = 300;
    let dev = connect(cfg, json!({"hang_on_upload": "hang.gcode"})).await;
    let before = pid_of(&dev.status().await.unwrap());

    let started = Instant::now();
    let err = dev
        .upload("hang.gcode", Bytes::from_static(b"x"))
        .await
        .unwrap_err();
    assert!(matches!(err, DeviceError::Unreachable(_)), "{err:?}");
    assert!(
        started.elapsed() < Duration::from_secs(4),
        "timeout must be enforced"
    );

    eventually("fresh plugin process", || async {
        matches!(dev.status().await, Ok(s) if s.state == PrinterState::Idle && pid_of(&s) != before)
    })
    .await;
    dev.upload("fine.gcode", Bytes::from_static(b"x"))
        .await
        .unwrap();
}

#[tokio::test]
async fn plugin_process_is_killed_when_the_device_is_dropped() {
    let dev = connect(config("mock"), json!({})).await;
    let pid = pid_of(&dev.status().await.unwrap());
    let proc_dir = PathBuf::from(format!("/proc/{pid}"));
    if !PathBuf::from("/proc/self").exists() {
        return; // no procfs on this platform
    }
    assert!(proc_dir.exists());
    drop(dev);
    eventually("plugin process gone", || async { !proc_dir.exists() }).await;
}

#[tokio::test]
async fn driver_rejects_bad_config_and_missing_programs() {
    assert!(PluginDriver::new(PluginConfig::new("x", vec![])).is_err());
    assert!(PluginDriver::new(PluginConfig::new("", vec!["a".into()])).is_err());

    let driver = PluginDriver::new(PluginConfig::new(
        "ghost",
        vec!["/definitely/not/here".into()],
    ))
    .unwrap();
    let err = driver
        .connect("dev_g".into(), "Ghost".into(), json!({}))
        .await
        .err()
        .expect("connect fails");
    assert!(matches!(err, DeviceError::Unreachable(_)), "{err:?}");
}

#[tokio::test]
async fn a_plugin_that_never_answers_info_fails_to_connect() {
    // `sleep` reads nothing and never answers, so the handshake must time out rather than hang the server.
    let mut cfg = PluginConfig::new("silent", vec!["sleep".into(), "30".into()]);
    cfg.call_timeout_ms = 200;
    let driver = PluginDriver::new(cfg).unwrap();
    let started = Instant::now();
    let err = driver
        .connect("dev_s".into(), "Silent".into(), json!({}))
        .await
        .err()
        .expect("connect fails");
    assert!(matches!(err, DeviceError::Unreachable(_)), "{err:?}");
    assert!(started.elapsed() < Duration::from_secs(3));
}

#[tokio::test]
async fn registry_runs_plugin_devices_and_retries_a_missing_plugin() {
    let registry = DeviceRegistry::with_retry_interval(Duration::from_millis(30));
    registry.register_plugin(config("mock")).unwrap();
    let info = registry
        .add_device("mock", "Shelf printer", json!({}))
        .await
        .unwrap();
    assert_eq!(info.driver, "mock");
    assert_eq!(registry.get(&info.id).unwrap().info().model, "Mock Printer");

    // a plugin whose program is not installed yet: registered offline, never an error for the server
    registry
        .register_plugin(PluginConfig::new(
            "later",
            vec!["/definitely/not/here".into()],
        ))
        .unwrap();
    let report = registry
        .load(&[physical_device::DeviceConfig {
            id: "dev_later".into(),
            name: None,
            driver: "later".into(),
            config: serde_json::Value::Null,
        }])
        .await;
    assert_eq!(report.offline.len(), 1);
    let later = registry.get(&"dev_later".into()).unwrap();
    assert_eq!(later.status().await.unwrap().state, PrinterState::Offline);
}
