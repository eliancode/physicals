//! Records the goldens of the `physical-device` crate into `server/tests/golden/device/`.
//!
//! ```text
//! cargo build --release -p physical-device --examples
//! ./target/release/examples/golden_device          # about 40 s
//! ```
//!
//! Plugins are run through `golden/device/plugin.py`, which logs what crosses its stdin and stdout.
#![allow(dead_code, clippy::all)]

use physical_device::testing::{FakeConfig, FakeDriver, FakeOp, FakePrinter};
use physical_device::{
    DeviceConfig, DeviceDriver, DeviceError, DeviceLookup, DeviceRegistry, PluginConfig,
    PluginDriver, PrinterDevice, StartOptions,
};
#[path = "../src/plugin/protocol.rs"]
mod protocol;

use async_trait::async_trait;
use bytes::Bytes;
use physical_types::DeviceId;
use physical_types::device::{DeviceStatus, PrinterProfile};
use serde::Deserialize;
use serde_json::{Value, json};
use std::path::PathBuf;
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};
use tokio::sync::broadcast;
use tokio::time::sleep;

fn golden() -> PathBuf {
    PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("../../tests/golden/device")
}

fn write(name: &str, value: &Value) {
    let path = golden().join(name);
    std::fs::create_dir_all(path.parent().unwrap()).unwrap();
    std::fs::write(path, serde_json::to_string_pretty(value).unwrap() + "\n").unwrap();
}

fn error_json(e: &DeviceError) -> Value {
    let kind = match e {
        DeviceError::Unreachable(_) => "unreachable",
        DeviceError::Refused(_) => "refused",
        DeviceError::Unsupported(_) => "unsupported",
        DeviceError::Other(_) => "other",
    };
    json!({"error": {"kind": kind, "text": e.to_string()}})
}

/// Printed first, parsed second, so `f32` values keep their short form. No timestamp.
fn status_json(s: &DeviceStatus) -> Value {
    let mut v: Value = serde_json::from_str(&serde_json::to_string(s).unwrap()).unwrap();
    v.as_object_mut().unwrap().shift_remove("ts");
    v
}

fn to_value<T: serde::Serialize>(x: &T) -> Value {
    serde_json::from_str(&serde_json::to_string(x).unwrap()).unwrap()
}

fn unit(r: Result<(), DeviceError>) -> Value {
    r.map_or_else(|e| error_json(&e), |()| json!({"ok": true}))
}

fn opts(level_bed: bool) -> StartOptions {
    StartOptions {
        level_bed,
        time_lapse: false,
    }
}

/// One operation of a scenario, written as JSON so a C test can run the same list.
async fn apply(dev: &Arc<dyn PrinterDevice>, op: &Value) -> Value {
    let arg = |k: &str| op[k].as_str().unwrap_or("").to_string();
    match op["op"].as_str().unwrap() {
        "status" => dev
            .status()
            .await
            .map_or_else(|e| error_json(&e), |s| json!({"status": status_json(&s)})),
        "upload" => {
            let n = op["len"].as_u64().unwrap_or(1) as usize;
            unit(
                dev.upload(&arg("file_name"), Bytes::from(vec![b'g'; n]))
                    .await,
            )
        }
        "start" => unit(
            dev.start(&arg("file_name"), opts(op["level_bed"] == true))
                .await,
        ),
        "pause" => unit(dev.pause().await),
        "resume" => unit(dev.resume().await),
        "stop" => unit(dev.stop().await),
        "snapshot" => dev
            .snapshot()
            .await
            .map_or_else(|e| error_json(&e), |_| json!({"ok": true})),
        "time_lapse" => dev
            .time_lapse(&arg("file_name"))
            .await
            .map_or_else(|e| error_json(&e), |_| json!({"ok": true})),
        "info" => json!({"info": to_value(dev.info()), "profile": to_value(dev.profile())}),
        "sleep" => {
            sleep(Duration::from_millis(op["ms"].as_u64().unwrap())).await;
            Value::Null
        }
        other => panic!("unknown op {other}"),
    }
}

fn events(dev: &Arc<dyn PrinterDevice>, start: Instant) -> Arc<Mutex<Vec<Value>>> {
    let out: Arc<Mutex<Vec<Value>>> = Default::default();
    let o = out.clone();
    let mut rx = dev.subscribe();
    tokio::spawn(async move {
        loop {
            match rx.recv().await {
                Ok(s) => {
                    let mut st = status_json(&s);
                    if let Some(m) = st["message"].as_str().filter(|m| m.len() > 200) {
                        st["message"] = json!(format!("{} characters", m.len()));
                    }
                    o.lock()
                        .unwrap()
                        .push(json!({"t_ms": start.elapsed().as_millis() as u64, "status": st}))
                }
                Err(broadcast::error::RecvError::Lagged(_)) => {}
                Err(_) => return,
            }
        }
    });
    out
}

// ------------------------------------------------------------------------------------------------ plugins

struct Scenario {
    name: &'static str,
    about: &'static str,
    /// Arguments after `plugin.py LOG`.
    mode: Vec<String>,
    /// Overrides of PluginConfig.
    config: Value,
    device_config: Value,
    ops: Vec<Value>,
}

fn sc(
    name: &'static str,
    about: &'static str,
    mode: &[&str],
    config: Value,
    ops: Vec<Value>,
) -> Scenario {
    Scenario {
        name,
        about,
        mode: mode.iter().map(|s| s.to_string()).collect(),
        config,
        device_config: json!({}),
        ops,
    }
}

fn op(name: &str) -> Value {
    json!({ "op": name })
}
fn upload(name: &str, len: usize) -> Value {
    json!({"op": "upload", "file_name": name, "len": len})
}
fn pause_ms(ms: u64) -> Value {
    json!({"op": "sleep", "ms": ms})
}

fn replace(v: &mut Value, subs: &[(String, String)]) {
    match v {
        Value::String(s) => {
            for (from, to) in subs {
                *s = s.replace(from, to);
            }
        }
        Value::Array(a) => a.iter_mut().for_each(|x| replace(x, subs)),
        Value::Object(o) => o.values_mut().for_each(|x| replace(x, subs)),
        _ => {}
    }
}

fn temp_paths(v: &mut Value) {
    match v {
        Value::String(s) => {
            let prefix = format!("{}/physical-upload-", std::env::temp_dir().display());
            while let Some(i) = s.find(&prefix) {
                let end = i + prefix.len();
                let n = s[end..]
                    .find(|c: char| !c.is_ascii_alphanumeric())
                    .unwrap_or(s.len() - end);
                s.replace_range(i..end + n, "{TEMP_PATH}");
            }
        }
        Value::Array(a) => a.iter_mut().for_each(temp_paths),
        Value::Object(o) => o.values_mut().for_each(temp_paths),
        _ => {}
    }
}

async fn run_plugin(s: Scenario) -> (String, Value) {
    let dir = tempfile::tempdir().unwrap();
    let log = dir.path().join("log");
    std::fs::write(&log, "").unwrap();
    let work = dir.path().join("workdir");
    std::fs::create_dir(&work).unwrap();
    let mut command = vec![
        "python3".to_string(),
        "-I".into(),
        golden().join("plugin.py").display().to_string(),
        log.display().to_string(),
    ];
    command.extend(s.mode.clone());
    let mut cfg = PluginConfig::new("mock", command);
    for (k, v) in s.config.as_object().unwrap() {
        let n = v.as_u64().unwrap_or(0);
        match k.as_str() {
            "call_timeout_ms" => cfg.call_timeout_ms = n,
            "upload_timeout_ms" => cfg.upload_timeout_ms = n,
            "restart_backoff_ms" => cfg.restart_backoff_ms = n,
            "restart_backoff_max_ms" => cfg.restart_backoff_max_ms = n,
            "inline_upload_max_bytes" => cfg.inline_upload_max_bytes = n as usize,
            "env" => {
                cfg.env = v
                    .as_object()
                    .unwrap()
                    .iter()
                    .map(|(k, v)| (k.clone(), v.as_str().unwrap().into()))
                    .collect()
            }
            "working_dir" => {
                cfg.working_dir = Some(if v == "{WORKDIR}" {
                    work.clone()
                } else {
                    v.as_str().unwrap().into()
                })
            }
            "command" => {
                cfg.command = v
                    .as_array()
                    .unwrap()
                    .iter()
                    .map(|x| x.as_str().unwrap().into())
                    .collect()
            }
            other => panic!("unknown setting {other}"),
        }
    }

    let start = Instant::now();
    let wall = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .unwrap()
        .as_secs_f64();
    let driver = PluginDriver::new(cfg).unwrap();
    let mut steps = vec![];
    let mut pushed = Arc::default();
    let connected = driver
        .connect(
            "dev_p".into(),
            "Plugin printer".into(),
            s.device_config.clone(),
        )
        .await;
    let took = |since: Instant| since.elapsed().as_millis() as u64;
    let device = match connected {
        Ok(d) => {
            steps.push(json!({"t_ms": 0, "do": {"op": "connect"}, "result": {"ok": true}, "took_ms": took(start)}));
            pushed = events(&d, start);
            steps.push(json!({"t_ms": took(start), "do": {"op": "info"}, "result": apply(&d, &op("info")).await, "took_ms": 0}));
            Some(d)
        }
        Err(e) => {
            steps.push(json!({"t_ms": 0, "do": {"op": "connect"}, "result": error_json(&e), "took_ms": took(start)}));
            None
        }
    };
    if let Some(device) = &device {
        for o in &s.ops {
            let at = took(start);
            let began = Instant::now();
            // "concurrent": two ops in flight at once.
            let result = match o.get("concurrent").and_then(Value::as_array) {
                Some(both) => {
                    let (a, b) = tokio::join!(apply(device, &both[0]), async {
                        sleep(Duration::from_millis(100)).await;
                        apply(device, &both[1]).await
                    });
                    json!([a, b])
                }
                None => apply(device, o).await,
            };
            let mut step = json!({"t_ms": at, "do": o, "result": result, "took_ms": took(began)});
            if let Some(m) = step["result"]["status"]["message"]
                .as_str()
                .filter(|m| m.len() > 200)
            {
                step["result"]["status"]["message"] = json!(format!("{} characters", m.len()));
            }
            steps.push(step);
        }
    }

    sleep(Duration::from_millis(100)).await;
    let read_log = || -> Vec<Value> {
        std::fs::read_to_string(&log)
            .unwrap()
            .lines()
            .filter_map(|l| serde_json::from_str(l).ok())
            .collect()
    };
    let pids: Vec<u64> = read_log()
        .iter()
        .filter(|l| l["ev"] == "start")
        .map(|l| l["pid"].as_u64().unwrap())
        .collect();
    let alive = |pids: &[u64]| -> Vec<bool> {
        pids.iter()
            .map(|p| {
                std::fs::read_to_string(format!("/proc/{p}/stat"))
                    .is_ok_and(|s| !s.rsplit(") ").next().unwrap_or("").starts_with('Z'))
            })
            .collect()
    };
    let before_drop = alive(&pids);
    drop(device);
    sleep(Duration::from_millis(300)).await;
    let after_drop = alive(&pids);

    let mut lines = vec![];
    let mut temp_files_left = 0;
    for mut l in read_log() {
        let t = l["t"].as_f64().unwrap();
        let pid = l["pid"].as_u64().unwrap();
        let process = pids.iter().position(|p| *p == pid).map_or(0, |i| i + 1);
        let o = l.as_object_mut().unwrap();
        o.shift_remove("t");
        o.shift_remove("pid");
        o.shift_remove("mode");
        if l["ev"] == "in"
            && let Some(req) = l["line"]
                .as_str()
                .and_then(|x| serde_json::from_str::<Value>(x).ok())
            && let Some(path) = req["params"]["path"].as_str()
        {
            temp_files_left += u32::from(std::path::Path::new(path).exists());
        }
        let mut entry =
            json!({"t_ms": ((t - wall) * 1000.0).round().max(0.0) as u64, "process": process});
        entry
            .as_object_mut()
            .unwrap()
            .extend(l.as_object().unwrap().clone());
        lines.push(entry);
    }
    let mut config = s.config.clone();
    let mut mode = json!(s.mode);
    let mut out = json!({
        "scenario": s.name,
        "about": s.about,
        "plugin_args": mode.take(),
        "plugin_config": config.take(),
        "device_config": s.device_config,
        "steps": steps,
        "status_events": *pushed.lock().unwrap(),
        "wire": lines,
        "processes": {"started": pids.len(), "alive_before_drop": before_drop, "alive_after_drop": after_drop},
        "temp_upload_files_left": temp_files_left,
    });
    let mut subs: Vec<(String, String)> = pids
        .iter()
        .enumerate()
        .map(|(i, p)| (format!("pid={p}"), format!("pid={{PID_{}}}", i + 1)))
        .collect();
    // Longest first, so one pid that starts another is not cut.
    subs.sort_by_key(|(from, _)| std::cmp::Reverse(from.len()));
    subs.push((
        golden().join("plugin.py").display().to_string(),
        "{PLUGIN_PY}".into(),
    ));
    subs.push((golden().display().to_string(), "{GOLDEN_DEVICE}".into()));
    subs.push((dir.path().display().to_string(), "{DIR}".into()));
    replace(&mut out, &subs);
    temp_paths(&mut out);
    (s.name.to_string(), out)
}

fn lifecycle_ops() -> Vec<Value> {
    vec![
        op("status"),
        json!({"op": "start", "file_name": "a.gcode"}),
        upload("a.gcode", 40),
        op("status"),
        upload("big.gcode", 100_000),
        op("status"),
        json!({"op": "start", "file_name": "a.gcode", "level_bed": true}),
        pause_ms(100),
        json!({"op": "start", "file_name": "a.gcode"}),
        op("pause"),
        op("status"),
        op("resume"),
        op("stop"),
        op("status"),
        op("pause"),
        op("snapshot"),
        json!({"op": "time_lapse", "file_name": "a.gcode"}),
    ]
}

fn body(v: Value) -> String {
    v.to_string()
}

fn plugin_scenarios() -> Vec<Scenario> {
    let mut out = vec![];
    let small = || json!({"inline_upload_max_bytes": 64});
    out.push(sc("lifecycle", "Every request of the protocol. Uploads over 64 bytes (default 262144) go through a temp file.", &["mock"], small(), lifecycle_ops()));
    out.push(sc(
        "inline_boundary",
        "The default inline limit: 262144 bytes travel in the request, 262145 by path.",
        &["mock"],
        json!({}),
        vec![
            upload("a.gcode", 262_144),
            upload("b.gcode", 262_145),
            upload("e.gcode", 0),
        ],
    ));
    out.push(sc(
        "file_names",
        "Names the driver refuses before sending anything (and some it lets through).",
        &["mock"],
        json!({}),
        [
            "",
            "..",
            "../x.gcode",
            "a/b.gcode",
            "a\\b",
            "a\u{0}b",
            "a\nb",
            "a\u{7f}",
            "a\u{85}b",
            ".",
            ".hidden",
            "ü ?.gcode",
            " x ",
        ]
        .iter()
        .flat_map(|n| [upload(n, 1), json!({"op": "start", "file_name": n})])
        .collect(),
    ));

    for (name, about, info) in [
        (
            "info_protocol_2",
            "A newer protocol is refused.",
            json!({"ok": true, "result": {"model": "X", "protocol": 2}}),
        ),
        (
            "info_protocol_0",
            "An older or zero protocol is accepted.",
            json!({"ok": true, "result": {"model": "X", "protocol": 0}}),
        ),
        (
            "info_without_protocol",
            "`protocol` may be left out; unknown fields are ignored.",
            json!({"ok": true, "result": {"model": "X", "extra": 1}}),
        ),
        (
            "info_protocol_string",
            "A protocol that is not a number.",
            json!({"ok": true, "result": {"model": "X", "protocol": "1"}}),
        ),
        (
            "info_without_model",
            "`model` is required.",
            json!({"ok": true, "result": {"protocol": 1}}),
        ),
        ("info_no_result", "ok without result.", json!({"ok": true})),
        (
            "info_refused",
            "The plugin refuses the handshake.",
            json!({"ok": false, "error": {"kind": "refused", "message": "bad credentials"}}),
        ),
    ] {
        out.push(sc(name, about, &["info", &body(info)], json!({}), vec![]));
    }
    for (name, about, profile) in [
        (
            "profile_minimal",
            "bed_origin and time_lapse are optional.",
            json!({"ok": true, "result": {"bed_mm": [10, 20, 30], "nozzle_mm": 0.4, "preset_family": "p", "materials": []}}),
        ),
        (
            "profile_full",
            "A plugin's time_lapse is forced to false.",
            json!({"ok": true, "result": {"bed_mm": [10, 20, 30], "bed_origin": [-5, -10], "nozzle_mm": 0.6, "preset_family": "p", "materials": ["PLA"], "time_lapse": true, "extra": 1}}),
        ),
        (
            "profile_bad",
            "A missing field.",
            json!({"ok": true, "result": {"bed_mm": [10, 20], "nozzle_mm": 0.4}}),
        ),
        (
            "profile_error",
            "profile answered with an error: connect fails.",
            json!({"ok": false, "error": {"kind": "unsupported", "message": "no"}}),
        ),
    ] {
        out.push(sc(
            name,
            about,
            &["profile", &body(profile)],
            json!({}),
            vec![],
        ));
    }
    out.push(sc(
        "info_never",
        "No answer to info within call_timeout_ms.",
        &["never", "info"],
        json!({"call_timeout_ms": 500}),
        vec![],
    ));
    out.push(sc(
        "profile_never",
        "No answer to profile.",
        &["never", "profile"],
        json!({"call_timeout_ms": 500}),
        vec![],
    ));
    out.push(sc(
        "info_exits",
        "The process exits instead of answering info.",
        &["exit_on", "info"],
        json!({}),
        vec![],
    ));
    out.push(sc(
        "missing_program",
        "The program does not exist.",
        &["mock"],
        json!({"command": ["/definitely/not/here"]}),
        vec![],
    ));
    out.push(sc(
        "missing_working_dir",
        "The working directory does not exist.",
        &["mock"],
        json!({"working_dir": "/definitely/not/here"}),
        vec![],
    ));
    out.push(sc(
        "env_and_working_dir",
        "env is added to the server's environment; working_dir is the process's.",
        &["env"],
        json!({"env": {"GOLDEN_ENV": "hello"}, "working_dir": "{WORKDIR}"}),
        vec![],
    ));

    let st = || vec![op("status"), upload("a.gcode", 4), op("status")];
    out.push(sc("garbage_lines", "Junk, unknown ids, non-integer ids and duplicate answers around every answer: all ignored.", &["garbage"], json!({}), st()));
    out.push(sc("oversized_lines", "10 MB lines. The reference has no line limit: the junk line is ignored, the long message is accepted.", &["oversized"], json!({}), vec![op("status")]));
    out.push(sc(
        "non_utf8_line",
        "A line that is not UTF-8 ends the reading: the process is killed and restarted.",
        &["non_utf8"],
        json!({"restart_backoff_ms": 2000}),
        vec![op("status"), op("status"), upload("a.gcode", 4)],
    ));
    out.push(sc(
        "crlf",
        "CR LF line ends are accepted.",
        &["crlf"],
        json!({}),
        vec![op("status")],
    ));
    out.push(sc(
        "out_of_order",
        "Two requests in flight, answered in reverse order, matched by id.",
        &["out_of_order"],
        json!({}),
        vec![json!({"concurrent": [op("status"), op("pause")]})],
    ));
    out.push(sc(
        "early_events",
        "An event before the info answer is delivered to nobody yet (nothing has subscribed).",
        &["early_events"],
        json!({}),
        vec![op("status")],
    ));
    let ev = [
        r#"{"event":"status","status":{"state":"printing","progress":1.5,"layer":3,"total_layers":10,"remaining_s":5,"nozzle_c":215.3,"bed_c":60,"job_file":"p.gcode","message":"m"}}"#,
        r#"{"event":"status","status":{"state":"printing","progress":-1}}"#,
        r#"{"event":"status","status":{"state":"finished","job_cancelled":true}}"#,
        r#"{"event":"status","status":{"state":"finished","job_cancelled":null,"progress":null}}"#,
        r#"{"event":"status","status":{"state":"offline","unknown_field":1}}"#,
        r#"{"event":"status","status":{"state":"Printing"}}"#,
        r#"{"event":"status","status":{"state":"idle","layer":-1}}"#,
        r#"{"event":"status","status":{"state":"idle","layer":1.5}}"#,
        r#"{"event":"status","status":{"state":"idle","progress":"0.5"}}"#,
        r#"{"event":"status","status":null}"#,
        r#"{"event":"status","status":{"state":"busy"},"id":1,"ok":true}"#,
        r#"{"event":"log","status":{"state":"busy"}}"#,
    ];
    let mut mode = vec!["events"];
    mode.extend(ev);
    out.push(sc("status_events", "Pushed events: clamping, ignored fields, bad events dropped. device_id and ts come from the server.", &mode, json!({}), vec![op("status"), pause_ms(100)]));

    let mut mode = vec!["status".to_string()];
    for kind in ["unreachable", "refused", "unsupported", "other", "weird"] {
        mode.push(body(
            json!({"ok": false, "error": {"kind": kind, "message": format!("it is {kind}")}}),
        ));
    }
    for b in [
        json!({"ok": false, "error": {"kind": "refused"}}),
        json!({"ok": false, "error": {"message": "no kind"}}),
        json!({"ok": false, "error": "a string"}),
        json!({"ok": false}),
        json!({}),
        json!({"ok": "true", "result": {"state": "idle"}}),
        json!({"ok": true}),
        json!({"ok": true, "result": {}}),
        json!({"ok": true, "result": {"state": "sleeping"}}),
        json!({"ok": true, "result": {"state": "idle", "progress": 7}}),
    ] {
        mode.push(body(b));
    }
    let n = mode.len() - 1;
    let refs: Vec<&str> = mode.iter().map(String::as_str).collect();
    out.push(sc("status_errors", "Each status call gets another answer. An `unreachable` error becomes an offline status; the others are errors.", &refs, json!({}), (0..n).map(|_| op("status")).collect()));
    out.push(sc(
        "command_errors",
        "Commands pass the error kind through, `unreachable` included.",
        &refs,
        json!({}),
        (0..9).map(|_| op("pause")).collect(),
    ));

    out.push(sc(
        "slow_within_timeout",
        "An answer just inside call_timeout_ms.",
        &["slow", "status", "300"],
        json!({"call_timeout_ms": 1500}),
        vec![op("status")],
    ));
    out.push(sc(
        "slow_status",
        "status over the limit: offline status (not an error), process killed and restarted.",
        &["slow", "status", "3000"],
        json!({"call_timeout_ms": 500, "restart_backoff_ms": 1000}),
        vec![
            op("status"),
            op("status"),
            op("pause"),
            pause_ms(1600),
            op("info"),
        ],
    ));
    out.push(sc(
        "never_pause",
        "A command that is never answered.",
        &["never", "pause"],
        json!({"call_timeout_ms": 500, "restart_backoff_ms": 200}),
        vec![op("pause"), pause_ms(800), op("status")],
    ));
    out.push(sc("never_upload", "upload has its own limit, upload_timeout_ms.", &["never", "upload"], json!({"call_timeout_ms": 5000, "upload_timeout_ms": 700, "restart_backoff_ms": 200, "inline_upload_max_bytes": 8}), vec![upload("a.gcode", 100), pause_ms(800), op("status")]));
    out.push(sc(
        "timeout_kills_other_calls",
        "One call times out while another waits: the other fails when the process is killed.",
        &["never", "pause"],
        json!({"call_timeout_ms": 500, "upload_timeout_ms": 5000, "restart_backoff_ms": 2000}),
        vec![json!({"concurrent": [op("pause"), op("pause")]})],
    ));
    out.push(sc(
        "exit_mid_call",
        "The process exits during a call.",
        &["exit_on", "upload"],
        json!({"restart_backoff_ms": 500}),
        vec![
            upload("a.gcode", 4),
            op("status"),
            upload("a.gcode", 4),
            op("pause"),
            pause_ms(1000),
            op("status"),
        ],
    ));
    out.push(sc(
        "close_stdout",
        "stdout closed, process still alive: it is killed and restarted.",
        &["close_stdout"],
        json!({"restart_backoff_ms": 2000}),
        vec![op("status"), op("status"), pause_ms(100)],
    ));
    out.push(sc(
        "stdin_not_read",
        "The plugin stops reading: a request larger than the pipe buffer cannot be written.",
        &["no_read_after_handshake"],
        json!({"upload_timeout_ms": 700, "restart_backoff_ms": 2000}),
        vec![upload("a.gcode", 200_000), op("status")],
    ));
    out.push(sc("crash_loop", "Dies after every handshake. Restart waits double from restart_backoff_ms up to the maximum (not reset: never up 30 s).", &["crash_loop"], json!({"restart_backoff_ms": 200, "restart_backoff_max_ms": 800}), vec![pause_ms(4000)]));
    out.push(sc("failed_handshakes", "After one crash the next three processes die at info: the waits keep doubling, then a good start.", &["fail_handshake", "3"], json!({"restart_backoff_ms": 100, "restart_backoff_max_ms": 30000}), vec![op("pause"), op("status"), pause_ms(2500), op("status")]));
    out.push(sc(
        "backoff_reset_after_30s",
        "Crash, crash, 31 s up, crash: the last wait is restart_backoff_ms again.",
        &["exit_on", "pause"],
        json!({"restart_backoff_ms": 300, "restart_backoff_max_ms": 30000}),
        vec![
            op("pause"),
            pause_ms(800),
            op("pause"),
            pause_ms(31_500),
            op("pause"),
            pause_ms(800),
            op("status"),
        ],
    ));
    out
}

/// The same driver calls against the Rust example plugin must put the same lines on the wire as `plugin.py mock`.
async fn compare_with_rust_plugin(python: &Value) -> Value {
    let example = std::env::current_exe()
        .unwrap()
        .with_file_name("mock_printer_plugin");
    assert!(
        example.exists(),
        "build it: cargo build --release -p physical-device --examples"
    );
    let s = sc(
        "lifecycle",
        "",
        &["tee", &example.display().to_string()],
        json!({"inline_upload_max_bytes": 64}),
        lifecycle_ops(),
    );
    let (_, rust) = run_plugin(s).await;
    let lines = |v: &Value| -> Vec<Value> {
        v["wire"]
            .as_array()
            .unwrap()
            .iter()
            .filter(|l| l["ev"] == "in" || l["ev"] == "out")
            .map(|l| {
                let mut x = l.clone();
                x.as_object_mut().unwrap().shift_remove("t_ms");
                // The real process behind `tee` reports its own pid.
                if let Some(line) = x["line"].as_str() {
                    let mut line = line.to_string();
                    if let Some(i) = line.find("pid=") {
                        let end = line[i + 4..]
                            .find(|c: char| {
                                c != '{' && c != '}' && c != '_' && !c.is_ascii_alphanumeric()
                            })
                            .unwrap()
                            + i
                            + 4;
                        line.replace_range(i..end, "pid=N");
                    }
                    x["line"] = json!(line);
                }
                x
            })
            .collect()
    };
    let (a, b) = (lines(python), lines(&rust));
    // Each direction on its own: `tee` logs the two from two threads, so their interleaving is not fixed.
    for ev in ["in", "out"] {
        let of =
            |v: &[Value]| -> Vec<Value> { v.iter().filter(|x| x["ev"] == ev).cloned().collect() };
        assert_eq!(
            of(&a),
            of(&b),
            "plugin.py and mock_printer_plugin differ ({ev})"
        );
    }
    json!({"about": "The lifecycle run with examples/mock_printer_plugin.rs behind `plugin.py tee` put the same lines on the wire as `plugin.py mock` (pid aside).",
           "lines_compared": a.len(), "same": true})
}

// ------------------------------------------------------------------------------------------------ registry

/// A driver whose `connect` follows the script in the device config:
/// `{"outcomes": [{"error": "unreachable", "message": "m", "takes_ms": 0}, {"ok": true}], "model": "M"}`.
/// The last outcome repeats. The connected device is a `FakePrinter`.
struct Scripted {
    id: &'static str,
    profile: bool,
    start: Instant,
    attempts: Mutex<Vec<Value>>,
    printers: Mutex<Vec<Arc<FakePrinter>>>,
}

#[async_trait]
impl DeviceDriver for Scripted {
    fn id(&self) -> &str {
        self.id
    }
    fn static_profile(&self) -> Option<PrinterProfile> {
        self.profile.then(|| PrinterProfile {
            bed_mm: [1.0, 2.0, 3.0],
            bed_origin: [0.0, 0.0],
            nozzle_mm: 0.4,
            preset_family: "static".into(),
            materials: vec!["PLA".into()],
            time_lapse: true,
        })
    }
    async fn connect(
        &self,
        id: DeviceId,
        name: String,
        config: Value,
    ) -> Result<Arc<dyn PrinterDevice>, DeviceError> {
        let n = self
            .attempts
            .lock()
            .unwrap()
            .iter()
            .filter(|a| a["device"] == id.as_str())
            .count();
        self.attempts.lock().unwrap().push(json!({"t_ms": self.start.elapsed().as_millis() as u64, "device": id.as_str(), "name": name, "config": config}));
        let outcomes = config["outcomes"].as_array().cloned().unwrap_or_default();
        let o = outcomes
            .get(n)
            .or(outcomes.last())
            .cloned()
            .unwrap_or(json!({"ok": true}));
        sleep(Duration::from_millis(o["takes_ms"].as_u64().unwrap_or(0))).await;
        let message = o["message"].as_str().unwrap_or("m").to_string();
        match o["error"].as_str() {
            Some("unreachable") => Err(DeviceError::Unreachable(message)),
            Some("refused") => Err(DeviceError::Refused(message)),
            Some("unsupported") => Err(DeviceError::Unsupported(message)),
            Some("other") => Err(DeviceError::Other(message)),
            _ => {
                let cfg = FakeConfig {
                    model: config["model"].as_str().unwrap_or("Fake Printer").into(),
                    ..Default::default()
                };
                let p = FakePrinter::with_config(id, name, cfg);
                self.printers.lock().unwrap().push(p.clone());
                Ok(p)
            }
        }
    }
}

struct Reg {
    start: Instant,
    registry: DeviceRegistry,
    drivers: [Arc<Scripted>; 2],
    log: Vec<Value>,
}

impl Reg {
    fn new(retry_ms: Option<u64>) -> Reg {
        let start = Instant::now();
        let registry = retry_ms.map_or_else(DeviceRegistry::new, |ms| {
            DeviceRegistry::with_retry_interval(Duration::from_millis(ms))
        });
        let driver = |id, profile| {
            Arc::new(Scripted {
                id,
                profile,
                start,
                attempts: Default::default(),
                printers: Default::default(),
            })
        };
        let drivers = [driver("scripted", false), driver("scripted-profile", true)];
        for d in &drivers {
            registry.register_driver(d.clone());
        }
        Reg {
            start,
            registry,
            drivers,
            log: vec![],
        }
    }

    fn push(&mut self, action: Value, result: Value) {
        self.log.push(json!({"t_ms": self.start.elapsed().as_millis() as u64, "do": action, "result": result}));
    }

    async fn load(&mut self, configs: Value) {
        #[derive(Deserialize)]
        struct C(Vec<DeviceConfig>);
        let c: C = serde_json::from_value(configs.clone()).unwrap();
        let r = self.registry.load(&c.0).await;
        let result = json!({
            "online": r.online.iter().map(to_value).collect::<Vec<_>>(),
            "offline": r.offline.iter().map(|(id, why)| json!([id.as_str(), why])).collect::<Vec<_>>(),
            "rejected": r.rejected.iter().map(|(id, e)| { let mut v = error_json(e); v["id"] = json!(id.as_str()); v }).collect::<Vec<_>>(),
            "all_registered": r.all_registered(),
        });
        self.push(json!({"load": configs}), result);
    }

    async fn on(&mut self, id: &str, o: Value) {
        let result = match self.registry.get(&id.into()) {
            Some(d) => apply(&d, &o).await,
            None => json!("no such device"),
        };
        let mut action = o;
        action["device"] = json!(id);
        self.push(action, result);
    }

    fn finish(self, about: &str, retry_ms: Option<u64>, events: Value) -> Value {
        let attempts: Vec<Value> = self
            .drivers
            .iter()
            .flat_map(|d| d.attempts.lock().unwrap().clone())
            .collect();
        json!({
            "about": about,
            "retry_interval_ms": retry_ms.unwrap_or(physical_device::DEFAULT_RETRY_INTERVAL.as_millis() as u64),
            "driver_ids": self.registry.driver_ids(),
            "steps": self.log,
            "connect_attempts": attempts,
            "status_events": events,
            "devices_at_end": self.registry.infos().iter().map(to_value).collect::<Vec<_>>(),
        })
    }
}

fn down(n: usize) -> Value {
    let mut v: Vec<Value> = (1..=n)
        .map(|i| json!({"error": "unreachable", "message": format!("attempt {i}")}))
        .collect();
    v.push(json!({"ok": true}));
    json!(v)
}

async fn registry_scenarios() -> Value {
    let mut out = serde_json::Map::new();
    let never = json!([{"error": "unreachable", "message": "switched off"}]);

    let mut r = Reg::new(Some(5000));
    r.load(json!([
        {"id": "dev_on", "name": "On", "driver": "scripted"},
        {"id": "dev_off", "driver": "scripted", "config": {"outcomes": never}},
        {"id": "dev_off2", "name": "Known bed", "driver": "scripted-profile", "config": {"outcomes": [{"error": "refused", "message": "bad code"}]}},
        {"id": "dev_x", "driver": "nope"},
        {"id": "dev_on", "driver": "scripted"},
    ]))
    .await;
    for id in ["dev_on", "dev_off", "dev_off2", "dev_x"] {
        r.on(id, op("info")).await;
    }
    for o in [
        op("status"),
        upload("a.gcode", 1),
        json!({"op": "start", "file_name": "a.gcode"}),
        op("pause"),
        op("resume"),
        op("stop"),
        op("snapshot"),
        json!({"op": "time_lapse", "file_name": "a"}),
    ] {
        r.on("dev_off", o).await;
    }
    r.on("dev_on", op("snapshot")).await;
    r.on("dev_on", json!({"op": "time_lapse", "file_name": "a"}))
        .await;
    out.insert("load".into(), r.finish("A config is rejected only for an unknown driver or a repeated id; anything else registers, online or offline. A null config becomes {}. The name defaults to the id.", Some(5000), json!([])));

    let mut r = Reg::new(Some(100));
    r.load(
        json!([{"id": "dev_a", "driver": "scripted", "config": {"model": "Late", "outcomes": [
        {"error": "unreachable", "message": "first"},
        {"error": "unreachable", "message": "second", "takes_ms": 60},
        {"error": "refused", "message": "third", "takes_ms": 60},
        {"error": "other", "message": "fourth"},
        {"ok": true}]}}]),
    )
    .await;
    let dev = r.registry.get(&"dev_a".into()).unwrap();
    let pushed = events(&dev, r.start);
    for _ in 0..5 {
        r.on("dev_a", op("status")).await;
        r.on(
            "dev_a",
            pause_ms(if r.start.elapsed() < Duration::from_millis(100) {
                130
            } else {
                110
            }),
        )
        .await;
    }
    r.on("dev_a", pause_ms(300)).await;
    r.on("dev_a", op("info")).await;
    r.on("dev_a", upload("a.gcode", 3)).await;
    r.on("dev_a", json!({"op": "start", "file_name": "a.gcode"}))
        .await;
    r.on("dev_a", op("pause")).await;
    r.drivers[0].printers.lock().unwrap()[0].advance(3);
    r.push(json!("the fake printer ticks 3 times"), Value::Null);
    r.on("dev_a", pause_ms(50)).await;
    let e = json!(*pushed.lock().unwrap());
    out.insert("retry_until_connected".into(), r.finish("Each retry waits retry_interval after the previous attempt ENDED. Any error kind is retried. On success one status is sent to subscribers, then the device's updates are relayed.", Some(100), e));

    let mut r = Reg::new(Some(50));
    r.load(json!([{"id": "dev_a", "driver": "scripted", "config": {"outcomes": never}}]))
        .await;
    r.on("dev_a", pause_ms(230)).await;
    let removed = r.registry.remove_device(&"dev_a".into());
    r.push(json!({"remove_device": "dev_a"}), json!(removed));
    let again = r.registry.remove_device(&"dev_a".into());
    r.push(json!({"remove_device": "dev_a"}), json!(again));
    sleep(Duration::from_millis(300)).await;
    r.push(json!({"op": "sleep", "ms": 300}), Value::Null);
    out.insert(
        "remove_stops_retries".into(),
        r.finish(
            "Removing an offline device ends its retries.",
            Some(50),
            json!([]),
        ),
    );

    let mut r = Reg::new(Some(100));
    let add = |id: &'static str, driver: &'static str, name: &'static str, config: Value| {
        (id, driver, name, config)
    };
    for (id, driver, name, config) in [
        add("dev_1", "nope", "X", json!({})),
        add(
            "dev_1",
            "scripted",
            "X",
            json!({"outcomes": [{"error": "unreachable", "message": "off"}]}),
        ),
        add("dev_1", "scripted", "X", Value::Null),
        add("dev_1", "scripted", "Again", json!({})),
        add("dev_2", "scripted", "Y", json!({})),
    ] {
        let res = r
            .registry
            .add_device_with_id(id.into(), driver, name, config.clone())
            .await;
        let res = res.map_or_else(|e| error_json(&e), |i| json!({"info": to_value(&i)}));
        r.push(json!({"add_device_with_id": {"id": id, "driver": driver, "name": name, "config": config}}), res);
    }
    let fresh = r
        .registry
        .add_device("scripted", "New", json!({}))
        .await
        .unwrap();
    r.push(
        json!({"add_device": {"driver": "scripted", "name": "New"}}),
        json!({"id_prefix": &fresh.id.as_str()[..4], "id_len": fresh.id.as_str().len()}),
    );
    let mut v = r.finish("add_device fails when the driver cannot connect now; nothing is registered then. Listing order is registration order.", Some(100), json!([]));
    replace(
        &mut v,
        &[(fresh.id.as_str().to_string(), "{NEW_ID}".into())],
    );
    out.insert("add_device".into(), v);

    let mut r = Reg::new(None);
    r.load(json!([{"id": "dev_a", "driver": "scripted", "config": {"outcomes": down(2)}}]))
        .await;
    r.on("dev_a", pause_ms(31_000)).await;
    r.on("dev_a", op("status")).await;
    out.insert(
        "default_interval".into(),
        r.finish("DeviceRegistry::new retries every 15 s.", None, json!([])),
    );
    Value::Object(out)
}

// ------------------------------------------------------------------------------------------------ fake printer

async fn fake_printer_run(about: &str, config: Value, ops: Vec<Value>) -> Value {
    let cfg: FakeConfig = serde_json::from_value(config.clone()).unwrap();
    let p = FakePrinter::with_config("dev_t", "T", cfg);
    let dev: Arc<dyn PrinterDevice> = p.clone();
    let mut rx = dev.subscribe();
    let mut steps = vec![];
    for o in ops {
        let result = match o["op"].as_str().unwrap() {
            "advance" => {
                p.advance(o["n"].as_u64().unwrap() as u32);
                Value::Null
            }
            "run_to_completion" => json!(p.run_to_completion(o["n"].as_u64().unwrap() as u32)),
            "fail" => {
                p.fail(o["message"].as_str().unwrap());
                Value::Null
            }
            "set_state" => {
                p.set_state(serde_json::from_value(o["state"].clone()).unwrap());
                Value::Null
            }
            "inject_error" => {
                let target = match o["on"].as_str().unwrap() {
                    "status" => FakeOp::Status,
                    "upload" => FakeOp::Upload,
                    "start" => FakeOp::Start,
                    "pause" => FakeOp::Pause,
                    "resume" => FakeOp::Resume,
                    _ => FakeOp::Stop,
                };
                p.inject_error(target, DeviceError::Other("injected".into()));
                Value::Null
            }
            _ => apply(&dev, &o).await,
        };
        let mut broadcasts = vec![];
        while let Ok(s) = rx.try_recv() {
            broadcasts.push(status_json(&s));
        }
        steps.push(json!({"do": o, "result": result, "broadcasts": broadcasts, "status_after": status_json(&p.current_status())}));
    }
    json!({"about": about, "config": config, "info": to_value(dev.info()), "profile": to_value(dev.profile()),
           "steps": steps, "commands": p.commands(), "uploaded_files": p.uploaded_files()})
}

async fn fake_printer() -> Value {
    let start = |f: &str| json!({"op": "start", "file_name": f});
    let adv = |n: u32| json!({"op": "advance", "n": n});
    let set = |s: &str| json!({"op": "set_state", "state": s});
    let mut full = vec![
        op("status"),
        start("a.gcode"),
        upload("a.gcode", 3),
        op("pause"),
        op("resume"),
        op("stop"),
        start("a.gcode"),
        start("a.gcode"),
        adv(1),
        op("pause"),
        op("stop"),
    ];
    full.extend([
        start("a.gcode"),
        adv(2),
        adv(1),
        op("pause"),
        adv(3),
        op("pause"),
        op("resume"),
        op("resume"),
        json!({"op": "run_to_completion", "n": 100}),
        adv(2),
        op("stop"),
        start("a.gcode"),
        adv(5),
        op("stop"),
        op("status"),
        op("snapshot"),
        json!({"op": "time_lapse", "file_name": "a.gcode"}),
    ]);
    let mut states = vec![
        upload("a.gcode", 3),
        start("a.gcode"),
        adv(3),
        json!({"op": "fail", "message": "filament runout"}),
        start("a.gcode"),
        adv(1),
    ];
    for s in [
        "idle",
        "offline",
        "printing",
        "paused",
        "preparing",
        "busy",
        "finished",
        "error",
        "idle",
        "finished",
    ] {
        states.push(set(s));
    }
    states.extend([
        start("a.gcode"),
        set("offline"),
        op("status"),
        upload("x.gcode", 3),
        start("a.gcode"),
        op("pause"),
        op("resume"),
        op("stop"),
    ]);
    let mut injected = vec![];
    for t in ["status", "upload", "start", "pause", "resume", "stop"] {
        injected.push(json!({"op": "inject_error", "on": t}));
        let call = match t {
            "upload" => upload("a.gcode", 3),
            "start" => start("a.gcode"),
            other => op(other),
        };
        injected.extend([call.clone(), call]);
    }
    let mut odd = vec![upload("a.gcode", 3), start("a.gcode")];
    for _ in 0..5 {
        odd.push(adv(1));
    }
    let driver = FakeDriver::new();
    let mut configs = vec![];
    for c in [
        json!(null),
        json!({}),
        json!({"model": "Odd One", "bed_mm": [100, 100, 80], "print_ticks": 3}),
        json!({"unreachable": true}),
        json!({"bed_mm": "big"}),
        json!({"unknown": 1}),
        json!([1]),
    ] {
        let r = driver.connect("dev_a".into(), "A".into(), c.clone()).await;
        let r = r.map_or_else(
            |e| error_json(&e),
            |d| json!({"info": to_value(d.info()), "profile": to_value(d.profile())}),
        );
        configs.push(json!({"config": c, "result": r}));
    }
    driver.set_reachable(false);
    let off = driver
        .connect("dev_b".into(), "B".into(), Value::Null)
        .await
        .map(|_| ())
        .map_err(|e| error_json(&e))
        .unwrap_err();
    json!({
        "default_config": "bed 256^3, nozzle 0.4, family fake, materials PLA PETG, prepare_ticks 2, print_ticks 10, total_layers 100, seconds_per_tick 60, targets 220/60, ambient 25",
        "runs": {
            "job": fake_printer_run("A whole job with pause, resume and stop.", json!({"prepare_ticks": 2, "print_ticks": 4, "total_layers": 8}), full).await,
            "states": fake_printer_run("fail and set_state.", json!({}), states).await,
            "injected_errors": fake_printer_run("An injected error fires once.", json!({}), injected).await,
            "thirds": fake_printer_run("f32 progress and layer rounding.", json!({"print_ticks": 3, "total_layers": 7, "seconds_per_tick": 1, "prepare_ticks": 3}), odd.clone()).await,
            "zeroes": fake_printer_run("0 ticks behave like 1; 0 layers.", json!({"print_ticks": 0, "prepare_ticks": 0, "total_layers": 0}), odd).await,
        },
        "driver_connect": configs,
        "driver_switched_off": off,
    })
}

// ------------------------------------------------------------------------------------------------ tables

fn protocol_lines() -> Value {
    let lines = [
        r#"{"id":7,"ok":true,"result":{"a":1}}"#,
        r#"{"id":7,"ok":true}"#,
        r#"{"id":7,"ok":true,"result":null}"#,
        r#"{"id":0,"ok":true,"result":5}"#,
        r#"{"id":18446744073709551615,"ok":true}"#,
        r#"{"id":-1,"ok":true}"#,
        r#"{"id":1.0,"ok":true}"#,
        r#"{"id":"1","ok":true}"#,
        r#"{"ok":true}"#,
        r#"{"id":1}"#,
        r#"{"id":1,"ok":1,"result":{}}"#,
        r#"{"id":1,"ok":false,"error":{"kind":"unreachable","message":"m"}}"#,
        r#"{"id":1,"ok":false,"error":{"kind":"refused","message":"m"}}"#,
        r#"{"id":1,"ok":false,"error":{"kind":"unsupported","message":"m"}}"#,
        r#"{"id":1,"ok":false,"error":{"kind":"other","message":"m"}}"#,
        r#"{"id":1,"ok":false,"error":{"kind":"weird","message":"m"}}"#,
        r#"{"id":1,"ok":false,"error":{"kind":"refused","message":""}}"#,
        r#"{"id":1,"ok":false,"error":{}}"#,
        r#"{"id":1,"ok":false,"error":{"kind":5,"message":"m"}}"#,
        r#"{"id":1,"ok":false,"error":null}"#,
        r#"{"id":1,"ok":false}"#,
        r#"{"id":1,"ok":true,"result":{},"extra":1}"#,
        r#"  {"id":2,"ok":true}  "#,
        r#"{"event":"status","status":{"state":"printing","progress":0.5,"layer":3}}"#,
        r#"{"event":"status"}"#,
        r#"{"event":"status","status":{}}"#,
        r#"{"event":"status","status":{"state":"nope"}}"#,
        r#"{"event":"log","text":"hi"}"#,
        r#"{"event":null,"id":1,"ok":true}"#,
        r#"{"nothing":1}"#,
        "hello",
        "[1]",
        "7",
        r#""x""#,
        "{}",
        r#"{"id":1,"ok":true} x"#,
        r#"{"id":1,"id":2,"ok":true}"#,
    ];
    Value::Array(
        lines
            .iter()
            .map(|l| {
                let parsed = match protocol::parse_line(l) {
                    Ok(protocol::Incoming::Response { id, result }) => match result {
                        Ok(r) => json!({"response": id.to_string(), "result": r}),
                        Err(e) => {
                            let mut v = error_json(&e);
                            v["response"] = json!(id.to_string());
                            v
                        }
                    },
                    Ok(protocol::Incoming::Status(s)) => {
                        json!({"status_event": status_json(&s.into_status("dev_p".into()))})
                    }
                    Ok(protocol::Incoming::Ignored) => json!("ignored"),
                    // The reason is only logged.
                    Err(_) => json!("not protocol (logged, ignored)"),
                };
                json!({"line": l, "parsed": parsed})
            })
            .collect(),
    )
}

fn config_table() -> Value {
    #[derive(Deserialize)]
    struct File {
        #[serde(default)]
        devices: Vec<DeviceConfig>,
        #[serde(default)]
        plugins: Vec<PluginConfig>,
    }
    let inputs = [
        "[[plugins]]\nid = \"acme\"\ncommand = [\"/opt/acme\", \"--x\"]\n",
        "[[plugins]]\nid = \"acme\"\ncommand = [\"a\"]\nenv = { K = \"v\" }\nworking_dir = \"/w\"\ncall_timeout_ms = 1\nupload_timeout_ms = 2\nrestart_backoff_ms = 3\nrestart_backoff_max_ms = 4\ninline_upload_max_bytes = 5\nunknown = 1\n",
        "[[devices]]\nid = \"dev_cc2\"\nname = \"Centauri Carbon 2\"\ndriver = \"elegoo-cc2\"\n[devices.config]\nhost = \"192.168.1.50\"\nport = 1883\n\n[[devices]]\nid = \"dev_shelf\"\ndriver = \"acme\"\nunknown = 1\n",
        "[[plugins]]\nid = \"a\"\n",
        "[[plugins]]\ncommand = [\"a\"]\n",
        "[[devices]]\ndriver = \"a\"\n",
        "[[devices]]\nid = \"a\"\n",
    ];
    let parsed: Vec<Value> = inputs
        .iter()
        .map(|t| match toml::from_str::<File>(t) {
            Ok(f) => json!({"toml": t,
                "devices": f.devices.iter().map(|d| json!({"id": d.id.as_str(), "name": d.name, "driver": d.driver, "config": d.config})).collect::<Vec<_>>(),
                "plugins": f.plugins.iter().map(|p| json!({"id": p.id, "command": p.command, "env": p.env, "working_dir": p.working_dir,
                    "call_timeout_ms": p.call_timeout_ms, "upload_timeout_ms": p.upload_timeout_ms, "restart_backoff_ms": p.restart_backoff_ms,
                    "restart_backoff_max_ms": p.restart_backoff_max_ms, "inline_upload_max_bytes": p.inline_upload_max_bytes})).collect::<Vec<_>>()}),
            Err(e) => json!({"toml": t, "error": e.message()}),
        })
        .collect();
    let driver: Vec<Value> = [
        ("", vec!["a"]),
        ("  ", vec!["a"]),
        ("x", vec![]),
        ("x", vec![""]),
        ("x", vec![" "]),
        ("x", vec!["a", ""]),
    ]
    .into_iter()
    .map(|(id, command)| {
        let r = PluginDriver::new(PluginConfig::new(
            id,
            command.iter().map(|s| s.to_string()).collect(),
        ));
        let r = r.map_or_else(|e| error_json(&e), |_| json!({"ok": true}));
        json!({"id": id, "command": command, "result": r})
    })
    .collect();
    let errors: Vec<Value> = [
        DeviceError::Unreachable("X".into()),
        DeviceError::Refused("X".into()),
        DeviceError::Unsupported("X".into()),
        DeviceError::Other("X".into()),
    ]
    .iter()
    .map(error_json)
    .collect();
    json!({"protocol_version": physical_device::PROTOCOL_VERSION,
           "default_retry_interval_ms": physical_device::DEFAULT_RETRY_INTERVAL.as_millis() as u64,
           "toml": parsed, "plugin_driver_new": driver, "device_error_display": errors})
}

#[tokio::main]
async fn main() {
    write("protocol_lines.json", &protocol_lines());
    write("config.json", &config_table());
    write("fake_printer.json", &fake_printer().await);

    let only = std::env::args().nth(1);
    let registry = tokio::spawn(registry_scenarios());
    let tasks: Vec<_> = plugin_scenarios()
        .into_iter()
        .filter(|s| only.as_deref().is_none_or(|o| o == s.name))
        .collect();
    // The long one runs beside the others; the rest one at a time so their timings stay clean.
    let (long, short): (Vec<_>, Vec<_>) = tasks
        .into_iter()
        .partition(|s| s.name == "backoff_reset_after_30s");
    let long: Vec<_> = long
        .into_iter()
        .map(|s| tokio::spawn(run_plugin(s)))
        .collect();
    let mut lifecycle = None;
    for s in short {
        let (name, v) = run_plugin(s).await;
        if name == "lifecycle" {
            lifecycle = Some(v.clone());
        }
        write(&format!("plugin/{name}.json"), &v);
    }
    if let Some(v) = lifecycle {
        write(
            "plugin_rust_example.json",
            &compare_with_rust_plugin(&v).await,
        );
    }
    for t in long {
        let (name, v) = t.await.unwrap();
        write(&format!("plugin/{name}.json"), &v);
    }
    write("registry.json", &registry.await.unwrap());
}
