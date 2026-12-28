//! Records the goldens of the CC2 driver into `server/tests/golden/cc2/`.
//!
//! ```text
//! cargo run --release -p physical-device-cc2 --example golden_cc2            # tables + transcripts (~100 s)
//! cargo run --release -p physical-device-cc2 --example golden_cc2 -- verify  # driver against fake_printer.py
//! cargo run --release -p physical-device-cc2 --example golden_cc2 -- tables  # only the tables
//! ```
//!
//! Everything runs on 127.0.0.1 with kernel-picked ports. No broadcast, no real printer.
//! The crate's modules are compiled in by path so their private items and `testkit` are reachable.
#![allow(dead_code, clippy::all)]

#[path = "../src/camera.rs"]
mod camera;
#[path = "../src/codes.rs"]
mod codes;
#[path = "../src/config.rs"]
mod config;
#[path = "../src/core.rs"]
mod core;
#[path = "../src/discovery.rs"]
mod discovery;
#[path = "../src/driver.rs"]
mod driver;
#[path = "../src/mqtt.rs"]
mod mqtt;
#[path = "../src/printer.rs"]
mod printer;
#[path = "../src/testkit.rs"]
mod testkit;
#[path = "../src/upload.rs"]
mod upload;

use crate::core::Timings;
use crate::mqtt::{ConnectError, MqttConn, MqttConnector};
use async_trait::async_trait;
use bytes::Bytes;
use physical_device::{DeviceDriver, DeviceError, PrinterDevice, StartOptions, TimeLapse};
use physical_types::DeviceId;
use serde_json::{Map, Value, json};
use std::collections::{BTreeMap, HashMap};
use std::net::{IpAddr, Ipv4Addr};
use std::path::PathBuf;
use std::process::Stdio;
use std::sync::atomic::{AtomicBool, AtomicU16, AtomicUsize, Ordering};
use std::sync::{Arc, Mutex};
use std::time::Duration;
use tokio::io::{AsyncBufReadExt, AsyncReadExt, AsyncWriteExt, BufReader};
use tokio::net::{TcpListener, TcpStream, UdpSocket};
use tokio::sync::broadcast;
use tokio::time::{Instant, sleep};

const SN: &str = "F012AB";
const CODE: &str = "SECRET-7731";
const JPEG: [u8; 10] = [0xFF, 0xD8, 0xFF, 0xDB, 0x00, 0x04, 1, 2, 0xFF, 0xD9];
const MB: usize = 1 << 20;

fn golden() -> PathBuf {
    PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("../../tests/golden/cc2")
}

fn write(name: &str, value: &Value) {
    let path = golden().join(name);
    std::fs::create_dir_all(path.parent().unwrap()).unwrap();
    std::fs::write(path, serde_json::to_string_pretty(value).unwrap() + "\n").unwrap();
}

fn hex(b: &[u8]) -> String {
    b.iter().map(|x| format!("{x:02x}")).collect()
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

/// A status without its timestamp. Printed first, parsed second, so `f32` values keep their short form.
fn status_json(s: &physical_types::device::DeviceStatus) -> Value {
    let mut v: Value = serde_json::from_str(&serde_json::to_string(s).unwrap()).unwrap();
    v.as_object_mut().unwrap().shift_remove("ts");
    v
}

fn data(n: usize) -> Bytes {
    Bytes::from((0..n).map(|i| (i % 251) as u8).collect::<Vec<u8>>())
}

async fn closed_port() -> u16 {
    let l = TcpListener::bind("127.0.0.1:0").await.unwrap();
    l.local_addr().unwrap().port()
}

fn find(hay: &[u8], needle: &[u8]) -> Option<usize> {
    hay.windows(needle.len()).position(|w| w == needle)
}

// ------------------------------------------------------------------------------------------------ fake printer

/// Settings shared by the two back ends; see `fake_printer.py` for their meaning.
enum Fake {
    Rust {
        cc2: Arc<testkit::FakeCc2>,
        faults: Arc<Mutex<(usize, Vec<Value>)>>,
        ports: Ports,
    },
    Python {
        io: tokio::sync::Mutex<(
            tokio::process::Child,
            tokio::process::ChildStdin,
            tokio::io::Lines<BufReader<tokio::process::ChildStdout>>,
        )>,
        ports: Ports,
    },
}

#[derive(Clone, Copy)]
struct Ports {
    mqtt: u16,
    http: u16,
    camera: u16,
}

impl Fake {
    async fn new(python: bool, camera_on: bool) -> Fake {
        if python {
            let mut child = tokio::process::Command::new("python3")
                .arg("-I")
                .arg(golden().join("fake_printer.py"))
                .args(["--serial", SN, "--code", CODE, "--camera"])
                .arg(if camera_on { "on" } else { "off" })
                .stdin(Stdio::piped())
                .stdout(Stdio::piped())
                .kill_on_drop(true)
                .spawn()
                .expect("python3");
            let stdin = child.stdin.take().unwrap();
            let mut lines = BufReader::new(child.stdout.take().unwrap()).lines();
            let first: Value =
                serde_json::from_str(&lines.next_line().await.unwrap().unwrap()).unwrap();
            let port = |k: &str| first[k].as_u64().unwrap() as u16;
            return Fake::Python {
                ports: Ports {
                    mqtt: port("mqtt"),
                    http: port("http"),
                    camera: port("camera"),
                },
                io: tokio::sync::Mutex::new((child, stdin, lines)),
            };
        }
        let cc2 = testkit::FakeCc2::new(SN);
        let mqtt = testkit::mini_broker(cc2.clone(), CODE).await;
        let faults = Arc::new(Mutex::new((0usize, Vec::<Value>::new())));
        let http = serve_http(faults.clone()).await;
        let camera = closed_port().await;
        if camera_on {
            serve_camera(TcpListener::bind(("127.0.0.1", camera)).await.unwrap());
        } else {
            let cc2 = cc2.clone();
            tokio::spawn(async move {
                while cc2.requests_for(codes::M_CAMERA_STREAM).is_empty() {
                    sleep(Duration::from_millis(5)).await;
                }
                if !cc2
                    .state
                    .lock()
                    .unwrap()
                    .errors
                    .contains_key(&codes::M_CAMERA_STREAM)
                {
                    serve_camera(TcpListener::bind(("127.0.0.1", camera)).await.unwrap());
                }
            });
        }
        Fake::Rust {
            cc2,
            faults,
            ports: Ports { mqtt, http, camera },
        }
    }

    fn ports(&self) -> Ports {
        match self {
            Fake::Rust { ports, .. } | Fake::Python { ports, .. } => *ports,
        }
    }

    async fn set(&self, settings: Value) {
        match self {
            Fake::Rust { cc2, faults, .. } => {
                let mut st = cc2.state.lock().unwrap();
                for (k, v) in settings.as_object().unwrap() {
                    match k.as_str() {
                        "status" => st.status = v.clone(),
                        "history" => st.history = v.as_array().unwrap().clone(),
                        "file_detail" => st.file_detail = (!v.is_null()).then(|| v.clone()),
                        "register_error" => st.register_error = v.as_str().map(String::from),
                        "files" => {
                            for (n, s) in v.as_object().unwrap() {
                                st.files.insert(n.clone(), s.as_u64().unwrap());
                            }
                        }
                        "errors" => {
                            st.errors = v
                                .as_object()
                                .unwrap()
                                .iter()
                                .map(|(m, c)| (m.parse().unwrap(), c.as_i64().unwrap()))
                                .collect()
                        }
                        "silent" => {
                            st.silent = v
                                .as_array()
                                .unwrap()
                                .iter()
                                .map(|m| m.as_u64().unwrap() as u32)
                                .collect()
                        }
                        "http_faults" => {
                            *faults.lock().unwrap() = (0, v.as_array().unwrap().clone())
                        }
                        other => panic!("unknown setting {other}"),
                    }
                }
            }
            Fake::Python { io, .. } => {
                let mut io = io.lock().await;
                let mut cmd = json!({"cmd": "set"});
                cmd.as_object_mut()
                    .unwrap()
                    .extend(settings.as_object().unwrap().clone());
                io.1.write_all(format!("{cmd}\n").as_bytes()).await.unwrap();
                let answer = io.2.next_line().await.unwrap().unwrap();
                assert!(answer.contains("true"), "{answer}");
            }
        }
    }
}

fn http_reply(status: &str, body: &[u8]) -> Vec<u8> {
    let mut out = format!(
        "HTTP/1.1 {status}\r\ncontent-type: text/plain; charset=utf-8\r\ncontent-length: {}\r\n\r\n",
        body.len()
    )
    .into_bytes();
    out.extend_from_slice(body);
    out
}

fn percent_decode(s: &str) -> String {
    let b = s.as_bytes();
    let mut out = Vec::new();
    let mut i = 0;
    while i < b.len() {
        if b[i] == b'%' && i + 2 < b.len() {
            if let Ok(x) = u8::from_str_radix(&s[i + 1..i + 3], 16) {
                out.push(x);
                i += 3;
                continue;
            }
        }
        out.push(if b[i] == b'+' { b' ' } else { b[i] });
        i += 1;
    }
    String::from_utf8_lossy(&out).into_owned()
}

/// The Rust twin of `serve_http` in `fake_printer.py` (the behaviour of `upload::tests::fake_http`).
async fn serve_http(faults: Arc<Mutex<(usize, Vec<Value>)>>) -> u16 {
    let l = TcpListener::bind("127.0.0.1:0").await.unwrap();
    let port = l.local_addr().unwrap().port();
    tokio::spawn(async move {
        while let Ok((mut s, _)) = l.accept().await {
            let faults = faults.clone();
            tokio::spawn(async move {
                let mut buf = Vec::new();
                let mut tmp = vec![0u8; 65536];
                loop {
                    let end = loop {
                        if let Some(i) = find(&buf, b"\r\n\r\n") {
                            break i + 4;
                        }
                        match s.read(&mut tmp).await {
                            Ok(n) if n > 0 => buf.extend_from_slice(&tmp[..n]),
                            _ => return,
                        }
                    };
                    let head = String::from_utf8_lossy(&buf[..end]).into_owned();
                    buf.drain(..end);
                    let request = head.lines().next().unwrap().to_string();
                    let length: usize = head
                        .lines()
                        .find_map(|l| {
                            l.to_ascii_lowercase()
                                .strip_prefix("content-length:")
                                .map(|v| v.trim().parse().unwrap())
                        })
                        .unwrap_or(0);
                    let fault = {
                        let mut f = faults.lock().unwrap();
                        let index = f.0;
                        f.0 += 1;
                        f.1.iter().find(|x| x["at"] == index).cloned()
                    };
                    let after_head = fault.as_ref().is_some_and(|f| f["after_head"] == true);
                    if !after_head {
                        while buf.len() < length {
                            match s.read(&mut tmp).await {
                                Ok(n) if n > 0 => buf.extend_from_slice(&tmp[..n]),
                                _ => return,
                            }
                        }
                        buf.drain(..length);
                    }
                    if let Some(f) = fault {
                        if let Some(raw) = f["raw"].as_str() {
                            let _ = s.write_all(raw.as_bytes()).await;
                        }
                        if after_head {
                            let _ = s.shutdown().await;
                            let _ = tokio::time::timeout(Duration::from_secs(1), async {
                                while matches!(s.read(&mut tmp).await, Ok(n) if n > 0) {}
                            })
                            .await;
                        }
                        if f["close"] == true || after_head {
                            return;
                        }
                        continue;
                    }
                    let mut parts = request.split(' ');
                    let (method, path) = (parts.next().unwrap(), parts.next().unwrap());
                    let answer = if method == "PUT" && path == "/upload" {
                        http_reply("200 OK", b"{\"error_code\":0}")
                    } else if method == "GET" && path.starts_with("/download?") {
                        let q: HashMap<String, String> = path["/download?".len()..]
                            .split('&')
                            .filter_map(|kv| kv.split_once('='))
                            .map(|(k, v)| (percent_decode(k), percent_decode(v)))
                            .collect();
                        let name = q.get("file_name").cloned().unwrap_or_default();
                        let token = q.get("X-Token").cloned().unwrap_or_default();
                        match name.as_str() {
                            "/gone.mp4" => http_reply("404 Not Found", b""),
                            "/refused.mp4" => http_reply("200 OK", b"{\"error_code\":1020}"),
                            "/page.mp4" => http_reply("200 OK", b"  <html>no</html>"),
                            "/empty.mp4" => http_reply("200 OK", b""),
                            _ => http_reply("200 OK", format!("video {name} {token}").as_bytes()),
                        }
                    } else {
                        http_reply("404 Not Found", b"")
                    };
                    if s.write_all(&answer).await.is_err() {
                        return;
                    }
                }
            });
        }
    });
    port
}

/// The stream of the test in `camera.rs`: one whole frame, then the next one cut off; never ends by itself.
fn camera_stream() -> Vec<u8> {
    let mut b = b"HTTP/1.1 200 OK\r\nContent-Type: multipart/x-mixed-replace; boundary=frame\r\n\r\n--frame\r\nContent-Type: image/jpeg\r\n".to_vec();
    b.extend(format!("Content-Length: {}\r\n\r\n", JPEG.len()).bytes());
    b.extend(JPEG);
    b.extend(b"\r\n--frame\r\nContent-Type: image/jpeg\r\n\r\n\xFF\xD8\xFF");
    b
}

fn serve_camera(l: TcpListener) {
    tokio::spawn(async move {
        while let Ok((mut s, _)) = l.accept().await {
            tokio::spawn(async move {
                let _ = s.read(&mut [0u8; 512]).await;
                let _ = s.write_all(&camera_stream()).await;
                while matches!(s.read(&mut [0u8; 512]).await, Ok(n) if n > 0) {}
            });
        }
    });
}

// ------------------------------------------------------------------------------------------------ recording proxy

#[derive(Clone)]
struct Chunk {
    at: Instant,
    channel: &'static str,
    conn: usize,
    /// "c2s" (driver to printer) or "s2c".
    dir: &'static str,
    /// `None`: this side closed.
    bytes: Option<Vec<u8>>,
}

type Log = Arc<Mutex<Vec<Chunk>>>;

struct Proxy {
    port: u16,
    target: Arc<AtomicU16>,
    drop_suback: Arc<AtomicBool>,
    /// Swallow everything the printer sends.
    blackhole: Arc<AtomicBool>,
    /// Accept and close at once: the printer is gone.
    down: Arc<AtomicBool>,
    kill: broadcast::Sender<()>,
}

impl Proxy {
    async fn new(channel: &'static str, target: u16, log: Log) -> Proxy {
        let l = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let port = l.local_addr().unwrap().port();
        Proxy::on(l, port, channel, target, log)
    }

    fn on(l: TcpListener, port: u16, channel: &'static str, target: u16, log: Log) -> Proxy {
        let target = Arc::new(AtomicU16::new(target));
        let drop_suback = Arc::new(AtomicBool::new(false));
        let blackhole = Arc::new(AtomicBool::new(false));
        let down = Arc::new(AtomicBool::new(false));
        let (kill, _) = broadcast::channel(4);
        let (t, ds, bh, dn, k) = (
            target.clone(),
            drop_suback.clone(),
            blackhole.clone(),
            down.clone(),
            kill.clone(),
        );
        tokio::spawn(async move {
            let mut conn = 0;
            while let Ok((client, _)) = l.accept().await {
                if dn.load(Ordering::SeqCst) {
                    continue;
                }
                let Ok(server) = TcpStream::connect(("127.0.0.1", t.load(Ordering::SeqCst))).await
                else {
                    continue;
                };
                let (cr, mut cw) = client.into_split();
                let (sr, mut sw) = server.into_split();
                for (mut from, dir) in [(cr, "c2s"), (sr, "s2c")] {
                    let mut to = if dir == "c2s" {
                        std::mem::replace(&mut sw, dummy_writer().await)
                    } else {
                        std::mem::replace(&mut cw, dummy_writer().await)
                    };
                    let (log, ds, bh) = (log.clone(), ds.clone(), bh.clone());
                    let mut kill = k.subscribe();
                    tokio::spawn(async move {
                        let mut tmp = vec![0u8; 65536];
                        let mut pending = Vec::new();
                        loop {
                            let n = tokio::select! {
                                _ = kill.recv() => break,
                                r = from.read(&mut tmp) => match r { Ok(n) if n > 0 => n, _ => break },
                            };
                            let mut out = tmp[..n].to_vec();
                            if dir == "s2c" && bh.load(Ordering::SeqCst) {
                                continue;
                            }
                            if dir == "s2c" && channel == "mqtt" && ds.load(Ordering::SeqCst) {
                                pending.extend_from_slice(&out);
                                out.clear();
                                while let Some(len) = mqtt_len(&pending) {
                                    let p: Vec<u8> = pending.drain(..len).collect();
                                    if p[0] >> 4 != 9 {
                                        out.extend(p);
                                    }
                                }
                            }
                            if out.is_empty() {
                                continue;
                            }
                            log.lock().unwrap().push(Chunk {
                                at: Instant::now(),
                                channel,
                                conn,
                                dir,
                                bytes: Some(out.clone()),
                            });
                            if to.write_all(&out).await.is_err() {
                                break;
                            }
                        }
                        log.lock().unwrap().push(Chunk {
                            at: Instant::now(),
                            channel,
                            conn,
                            dir,
                            bytes: None,
                        });
                        let _ = to.shutdown().await;
                    });
                }
                conn += 1;
            }
        });
        Proxy {
            port,
            target,
            drop_suback,
            blackhole,
            down,
            kill,
        }
    }
}

/// A write half to nowhere, to move the real ones out of their variables.
async fn dummy_writer() -> tokio::net::tcp::OwnedWriteHalf {
    let l = TcpListener::bind("127.0.0.1:0").await.unwrap();
    let c = TcpStream::connect(l.local_addr().unwrap()).await.unwrap();
    c.into_split().1
}

/// Length of the first whole MQTT packet in `b`.
fn mqtt_len(b: &[u8]) -> Option<usize> {
    let (mut len, mut shift, mut i) = (0usize, 0, 1);
    loop {
        let x = *b.get(i)?;
        len |= ((x & 0x7f) as usize) << shift;
        shift += 7;
        i += 1;
        if x & 0x80 == 0 {
            break;
        }
    }
    (b.len() >= i + len).then_some(i + len)
}

// ------------------------------------------------------------------------------------------------ decoding

fn mqtt_decode(p: &[u8]) -> Value {
    let mut i = 1;
    while p[i] & 0x80 != 0 {
        i += 1;
    }
    let body = &p[i + 1..];
    let text = |at: usize| {
        let n = u16::from_be_bytes([body[at], body[at + 1]]) as usize;
        (
            String::from_utf8_lossy(&body[at + 2..at + 2 + n]).into_owned(),
            at + 2 + n,
        )
    };
    let u16at = |at: usize| u16::from_be_bytes([body[at], body[at + 1]]);
    match p[0] >> 4 {
        1 => {
            let (proto, at) = text(0);
            let (level, flags, keep) = (body[at], body[at + 1], u16at(at + 2));
            let (client, at) = text(at + 4);
            let (user, at) = text(at);
            let (password, _) = text(at);
            json!({"type": "CONNECT", "protocol": proto, "level": level, "connect_flags": flags,
                   "keep_alive_s": keep, "client_id": client, "username": user, "password": password})
        }
        2 => json!({"type": "CONNACK", "session_present": body[0] & 1, "return_code": body[1]}),
        3 => {
            let qos = (p[0] >> 1) & 3;
            let (topic, mut at) = text(0);
            let mut out = json!({"type": "PUBLISH", "qos": qos, "retain": p[0] & 1, "dup": (p[0] >> 3) & 1, "topic": topic});
            if qos > 0 {
                out["packet_id"] = json!(u16at(at));
                at += 2;
            }
            out["payload"] = serde_json::from_slice(&body[at..])
                .unwrap_or_else(|_| json!(String::from_utf8_lossy(&body[at..])));
            out
        }
        4 => json!({"type": "PUBACK", "packet_id": u16at(0)}),
        8 => {
            let (mut at, mut topics) = (2, vec![]);
            while at < body.len() {
                let (t, next) = text(at);
                topics.push(json!({"topic": t, "qos": body[next]}));
                at = next + 1;
            }
            json!({"type": "SUBSCRIBE", "packet_id": u16at(0), "filters": topics})
        }
        9 => json!({"type": "SUBACK", "packet_id": u16at(0), "return_codes": body[2..].to_vec()}),
        12 => json!({"type": "PINGREQ"}),
        13 => json!({"type": "PINGRESP"}),
        14 => json!({"type": "DISCONNECT"}),
        other => json!({"type": other}),
    }
}

/// Length of the first whole HTTP message in `b` that has a `Content-Length` (0 when it has none).
fn http_len(b: &[u8]) -> Option<usize> {
    let end = find(b, b"\r\n\r\n")? + 4;
    let head = String::from_utf8_lossy(&b[..end]).to_ascii_lowercase();
    let n: usize = head
        .lines()
        .find_map(|l| {
            l.strip_prefix("content-length:")
                .and_then(|v| v.trim().parse().ok())
        })
        .unwrap_or(0);
    (b.len() >= end + n).then_some(end + n)
}

fn http_frame(p: &[u8]) -> Map<String, Value> {
    let mut out = Map::new();
    let Some(i) = find(p, b"\r\n\r\n") else {
        out.insert("hex".into(), json!(hex(p)));
        out.insert(
            "decoded".into(),
            json!({"incomplete_head": String::from_utf8_lossy(p)}),
        );
        return out;
    };
    let (head, body) = p.split_at(i + 4);
    let text = String::from_utf8_lossy(&p[..i]).into_owned();
    let mut lines = text.split("\r\n");
    let first = lines.next().unwrap_or("").to_string();
    let headers: Vec<Value> = lines
        .map(|l| {
            let (k, v) = l.split_once(": ").unwrap_or((l, ""));
            json!([k, v])
        })
        .collect();
    let mut decoded = json!({"start_line": first, "headers": headers, "body_len": body.len(),
                             "body_md5": upload::md5_hex(body)});
    if body.len() <= 256 && !body.is_empty() {
        match std::str::from_utf8(body) {
            Ok(t) => decoded["body_text"] = json!(t),
            Err(_) => decoded["body_hex"] = json!(hex(body)),
        }
    }
    if body.len() > 2048 {
        out.insert("hex_is".into(), json!("head only"));
        out.insert("hex".into(), json!(hex(head)));
    } else {
        out.insert("hex".into(), json!(hex(p)));
    }
    let announced: usize = String::from_utf8_lossy(head)
        .to_ascii_lowercase()
        .lines()
        .find_map(|l| {
            l.strip_prefix("content-length:")
                .and_then(|v| v.trim().parse().ok())
        })
        .unwrap_or(0);
    if body.len() < announced {
        // The other side hung up while this was being sent; how far it got differs from run to run.
        out.insert("truncated".into(), json!(true));
    }
    out.insert("decoded".into(), decoded);
    out
}

/// Replace run-dependent text everywhere in a JSON value.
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

/// Byte ranges of `needle` in `frame`.
fn spots(frame: &[u8], needle: &str, what: &str, skip: usize, out: &mut Vec<Value>) {
    let n = needle.as_bytes();
    let mut at = 0;
    while let Some(i) = find(&frame[at..], n) {
        out.push(json!({"offset": at + i + skip, "len": n.len() - skip, "what": what}));
        at += i + n.len();
    }
}

fn frames(log: &[Chunk], start: Instant, ports: &[(u16, &str)]) -> Vec<Value> {
    let mut bufs: BTreeMap<(&str, usize, &str), Vec<u8>> = BTreeMap::new();
    let mut raw: Vec<(u64, &str, usize, &str, Option<Vec<u8>>)> = vec![];
    for c in log {
        let t = c.at.duration_since(start).as_millis() as u64;
        let key = (c.channel, c.conn, c.dir);
        let buf = bufs.entry(key).or_default();
        match &c.bytes {
            Some(b) => {
                buf.extend_from_slice(b);
                loop {
                    let len = match c.channel {
                        "mqtt" => mqtt_len(buf),
                        "http" => http_len(buf),
                        _ if c.dir == "c2s" => http_len(buf),
                        _ => None, // the camera stream is one entry, emitted at the close
                    };
                    let Some(len) = len else { break };
                    raw.push((
                        t,
                        c.channel,
                        c.conn,
                        c.dir,
                        Some(buf.drain(..len).collect()),
                    ));
                }
            }
            None => {
                if !buf.is_empty() {
                    raw.push((t, c.channel, c.conn, c.dir, Some(std::mem::take(buf))));
                }
                raw.push((t, c.channel, c.conn, c.dir, None));
            }
        }
    }
    for ((channel, conn, dir), buf) in bufs {
        if !buf.is_empty() {
            raw.push((
                start.elapsed().as_millis() as u64,
                channel,
                conn,
                dir,
                Some(buf),
            ));
        }
    }

    let mut clients: Vec<String> = vec![];
    let mut requests: Vec<String> = vec![];
    let mut ids: HashMap<usize, Vec<i64>> = HashMap::new();
    let mut out = vec![];
    for (t, channel, conn, dir, bytes) in raw {
        let mut f = Map::new();
        f.insert("t_ms".into(), json!(t));
        f.insert("channel".into(), json!(channel));
        f.insert("conn".into(), json!(conn));
        f.insert("dir".into(), json!(dir));
        let Some(bytes) = bytes else {
            f.insert("closed".into(), json!(true));
            out.push(Value::Object(f));
            continue;
        };
        let mut varies = vec![];
        let mut subs: Vec<(String, String)> = vec![];
        if channel == "mqtt" {
            let mut d = mqtt_decode(&bytes);
            if let Some(c) = d["client_id"].as_str() {
                clients.push(c.to_string());
            }
            // The request id first shows in the SUBSCRIBE of its register_response topic.
            if let Some(r) = d["filters"][0]["topic"]
                .as_str()
                .and_then(|t| t.strip_suffix("/register_response"))
            {
                requests.push(r.rsplit('/').next().unwrap().to_string());
            }
            for (i, c) in clients.iter().enumerate() {
                spots(&bytes, c, "client_id", 0, &mut varies);
                subs.push((c.clone(), format!("{{CLIENT_ID_{}}}", i + 1)));
            }
            for (i, r) in requests.iter().enumerate() {
                spots(&bytes, r, "request_id", 0, &mut varies);
                subs.push((r.clone(), format!("{{REQUEST_ID_{}}}", i + 1)));
            }
            if let Some(id) = d["payload"]["id"].as_i64() {
                let seen = ids.entry(conn).or_default();
                if dir == "c2s" && !seen.contains(&id) {
                    seen.push(id);
                }
                let k = seen.iter().position(|x| *x == id).map_or(0, |k| k + 1);
                spots(
                    &bytes,
                    &format!("\"id\":{id}"),
                    "request number",
                    5,
                    &mut varies,
                );
                d["payload"]["id"] = json!(format!("{{ID_{k}}}"));
            }
            replace(&mut d, &subs);
            f.insert("hex".into(), json!(hex(&bytes)));
            f.insert("decoded".into(), d);
        } else {
            let mut h = http_frame(&bytes);
            for (port, name) in ports {
                spots(&bytes, &format!(":{port}"), name, 1, &mut varies);
                subs.push((format!(":{port}"), format!(":{{{name}}}")));
            }
            if let Some(d) = h.get_mut("decoded") {
                replace(d, &subs);
            }
            f.extend(h);
        }
        if !varies.is_empty() {
            f.insert("varies".into(), Value::Array(varies));
        }
        out.push(Value::Object(f));
    }
    out
}

// ------------------------------------------------------------------------------------------------ scenarios

struct Run {
    name: &'static str,
    about: &'static str,
    start: Instant,
    log: Log,
    fake: Fake,
    mqtt: Proxy,
    http: Proxy,
    camera: Option<Proxy>,
    camera_port: u16,
    steps: Mutex<Vec<Value>>,
    statuses: Arc<Mutex<Vec<Value>>>,
    dir: tempfile::TempDir,
    config: Mutex<Value>,
}

impl Run {
    async fn new(python: bool, camera_on: bool, name: &'static str, about: &'static str) -> Run {
        let fake = Fake::new(python, camera_on).await;
        let ports = fake.ports();
        let log: Log = Default::default();
        let mqtt = Proxy::new("mqtt", ports.mqtt, log.clone()).await;
        let http = Proxy::new("http", ports.http, log.clone()).await;
        let (camera, camera_port) = if camera_on {
            let p = Proxy::new("camera", ports.camera, log.clone()).await;
            let port = p.port;
            (Some(p), port)
        } else {
            // Off: no proxy may sit in front, or the port would accept. The frames of this channel are not recorded.
            (None, ports.camera)
        };
        Run {
            name,
            about,
            start: Instant::now(),
            log,
            fake,
            mqtt,
            http,
            camera,
            camera_port,
            steps: Default::default(),
            statuses: Default::default(),
            dir: tempfile::tempdir().unwrap(),
            config: Mutex::new(Value::Null),
        }
    }

    fn ms(&self) -> u64 {
        self.start.elapsed().as_millis() as u64
    }

    fn step(&self, action: Value, result: Value) {
        let mut s = json!({"t_ms": self.ms(), "do": action});
        if !result.is_null() {
            s["result"] = result;
        }
        self.steps.lock().unwrap().push(s);
    }

    async fn set(&self, settings: Value) {
        self.step(json!({"fake_set": settings}), Value::Null);
        self.fake.set(settings).await;
    }

    async fn try_connect(&self, code: &str, extra: Value) -> Option<Arc<dyn PrinterDevice>> {
        let path = self.dir.path().join("code");
        std::fs::write(&path, format!("{code}\n")).unwrap();
        let mut config = json!({"host": "127.0.0.1", "serial": SN, "mqtt_port": self.mqtt.port,
            "http_port": self.http.port, "camera_port": self.camera_port, "access_code_file": path,
            "poll_interval_ms": 60000, "request_timeout_ms": 1000});
        for (k, v) in extra.as_object().unwrap() {
            if v.is_null() {
                config.as_object_mut().unwrap().shift_remove(k);
            } else {
                config[k] = v.clone();
            }
        }
        let mut shown = config.clone();
        shown["mqtt_port"] = json!("{MQTT_PORT}");
        shown["http_port"] = json!("{HTTP_PORT}");
        shown["camera_port"] = json!("{CAMERA_PORT}");
        shown["access_code_file"] = json!(format!("file holding \"{code}\\n\""));
        if extra.get("discovery_port").is_some() {
            shown["discovery_port"] = json!("{DISCOVERY_PORT}");
        }
        *self.config.lock().unwrap() = shown;
        let began = Instant::now();
        let r = driver::Cc2Driver::new()
            .connect(DeviceId::from("dev_cc2"), "cc2".into(), config)
            .await;
        let took = began.elapsed().as_millis() as u64;
        match r {
            Ok(p) => {
                self.step(json!("connect"), json!({"ok": true, "took_ms": took}));
                let mut rx = p.subscribe();
                let (statuses, start) = (self.statuses.clone(), self.start);
                tokio::spawn(async move {
                    loop {
                        match rx.recv().await {
                            Ok(s) => statuses.lock().unwrap().push(
                                json!({"t_ms": start.elapsed().as_millis() as u64, "status": status_json(&s)}),
                            ),
                            Err(broadcast::error::RecvError::Lagged(_)) => {}
                            Err(_) => return,
                        }
                    }
                });
                // Let the poll that runs on "link up" finish, so later requests do not interleave with it.
                sleep(Duration::from_millis(300)).await;
                Some(p)
            }
            Err(e) => {
                let mut r = error_json(&e);
                r["took_ms"] = json!(took);
                self.step(json!("connect"), r);
                sleep(Duration::from_millis(200)).await;
                None
            }
        }
    }

    async fn connect(&self) -> Arc<dyn PrinterDevice> {
        self.try_connect(CODE, json!({})).await.expect("connect")
    }

    fn unit(&self, action: Value, r: Result<(), DeviceError>) {
        self.step(
            action,
            r.map_or_else(|e| error_json(&e), |()| json!({"ok": true})),
        );
    }

    async fn status(&self, p: &Arc<dyn PrinterDevice>) {
        let r = p.status().await;
        self.step(
            json!("status"),
            r.map_or_else(|e| error_json(&e), |s| json!({"status": status_json(&s)})),
        );
    }

    async fn start_print(
        &self,
        p: &Arc<dyn PrinterDevice>,
        file: &str,
        level_bed: bool,
        time_lapse: bool,
    ) {
        let r = p
            .start(
                file,
                StartOptions {
                    level_bed,
                    time_lapse,
                },
            )
            .await;
        self.unit(
            json!({"start": {"file_name": file, "level_bed": level_bed, "time_lapse": time_lapse}}),
            r,
        );
    }

    async fn upload(&self, p: &Arc<dyn PrinterDevice>, file: &str, len: usize) {
        let r = p.upload(file, data(len)).await;
        self.unit(
            json!({"upload": {"file_name": file, "len": len, "byte_i": "i % 251"}}),
            r,
        );
    }

    async fn snapshot(&self, p: &Arc<dyn PrinterDevice>) {
        let r = p.snapshot().await;
        self.step(
            json!("snapshot"),
            r.map_or_else(|e| error_json(&e), |b| json!({"jpeg_hex": hex(&b)})),
        );
    }

    async fn time_lapse(&self, p: &Arc<dyn PrinterDevice>, file: &str) {
        let r = p.time_lapse(file).await;
        self.step(
            json!({"time_lapse": file}),
            r.map_or_else(
                |e| error_json(&e),
                |t| match t {
                    TimeLapse::NotRecorded => json!({"time_lapse": "not_recorded"}),
                    TimeLapse::Rendering => json!({"time_lapse": "rendering"}),
                    TimeLapse::Ready(b) => {
                        json!({"time_lapse": "ready", "video_text": String::from_utf8_lossy(&b)})
                    }
                },
            ),
        );
    }

    /// The recorded scenario, with ports and temp paths replaced.
    async fn finish(self) -> (String, Value) {
        sleep(Duration::from_millis(150)).await;
        let mut ports = vec![
            (self.http.port, "HTTP_PORT"),
            (self.camera_port, "CAMERA_PORT"),
            (self.mqtt.port, "MQTT_PORT"),
        ];
        ports.push((self.fake.ports().mqtt, "MQTT_PORT"));
        let log = self.log.lock().unwrap().clone();
        let frames = frames(&log, self.start, &ports);
        let mut out = json!({
            "scenario": self.name,
            "about": self.about,
            "serial": SN,
            "driver_config": *self.config.lock().unwrap(),
            "steps": *self.steps.lock().unwrap(),
            "status_events": *self.statuses.lock().unwrap(),
            "frames": frames,
        });
        let mut subs: Vec<(String, String)> = ports
            .iter()
            .map(|(p, n)| (format!("127.0.0.1:{p}"), format!("127.0.0.1:{{{n}}}")))
            .collect();
        subs.push((self.dir.path().display().to_string(), "{DIR}".into()));
        for key in ["steps", "status_events"] {
            replace(&mut out[key], &subs);
        }
        (self.name.to_string(), out)
    }
}

fn history_job(begin: i64, name: &str, state: i64, url: &str) -> Value {
    json!({"task_name": name, "begin_time": begin, "time_lapse_video_status": state, "time_lapse_video_url": url})
}

/// The quick scenarios, one after the other.
async fn scenarios(python: bool) -> Vec<(String, Value)> {
    let mut out = vec![];

    let r = Run::new(
        python,
        true,
        "connect_and_register",
        "Connect, subscribe, register, first poll, one explicit status, drop the device.",
    )
    .await;
    let p = r.connect().await;
    r.status(&p).await;
    r.step(json!("drop the device"), Value::Null);
    drop(p);
    sleep(Duration::from_millis(300)).await;
    out.push(r.finish().await);

    let r = Run::new(
        python,
        true,
        "wrong_access_code",
        "The broker answers CONNACK 4; connect() is Refused and no error names a code.",
    )
    .await;
    r.try_connect("WRONG-4410", json!({})).await;
    out.push(r.finish().await);

    for (name, about, error) in [
        (
            "register_too_many",
            "Registration refused with \"too many clients\": Unreachable, with a hint.",
            "too many clients",
        ),
        (
            "register_refused",
            "Registration refused for another reason: Unreachable, no hint.",
            "not allowed",
        ),
    ] {
        let r = Run::new(python, true, name, about).await;
        r.set(json!({"register_error": error})).await;
        r.try_connect(CODE, json!({})).await;
        out.push(r.finish().await);
    }

    let r = Run::new(
        python,
        true,
        "register_without_suback",
        "The broker never sends SUBACK: the driver registers anyway after the 1 s grace.",
    )
    .await;
    r.mqtt.drop_suback.store(true, Ordering::SeqCst);
    r.step(json!("test drops every SUBACK"), Value::Null);
    let p = r.connect().await;
    drop(p);
    out.push(r.finish().await);

    let r = Run::new(python, true, "register_never_answered", "Nothing answers registration (wrong serial): connect() gives up after first_attempt_wait, 8 s.").await;
    r.try_connect(CODE, json!({"serial": "OTHERSN"})).await;
    out.push(r.finish().await);

    let r = Run::new(python, true, "status_polling", "poll_interval_ms 500. The status changes under the driver; status_events is what subscribe() delivered. The printer pushes nothing: the driver does not subscribe to api_status.").await;
    let p = r
        .try_connect(CODE, json!({"poll_interval_ms": 500}))
        .await
        .unwrap();
    sleep(Duration::from_millis(500)).await;
    r.set(json!({"status": testkit::printing_status("part.gcode", 50.0)}))
        .await;
    sleep(Duration::from_millis(1000)).await;
    r.status(&p).await;
    drop(p);
    out.push(r.finish().await);

    let r = Run::new(python, true, "start_options", "start() with every option combination; each accepted command is followed by a status request.").await;
    let p = r.connect().await;
    for level_bed in [false, true] {
        for time_lapse in [false, true] {
            r.start_print(&p, "part.gcode", level_bed, time_lapse).await;
        }
    }
    r.start_print(&p, "../x.gcode", false, false).await;
    drop(p);
    out.push(r.finish().await);

    let r = Run::new(python, true, "start_errors", "start() answered with error codes, a float code, and no answer at all (request_timeout_ms 1000).").await;
    let p = r.connect().await;
    for code in [1009, 1021, 1026, 4321] {
        r.set(json!({"errors": {"1020": code}})).await;
        r.start_print(&p, "part.gcode", false, false).await;
    }
    r.set(json!({"errors": {}, "silent": [1020]})).await;
    r.start_print(&p, "part.gcode", false, false).await;
    r.set(json!({"silent": [1002]})).await;
    r.status(&p).await;
    drop(p);
    out.push(r.finish().await);

    let r = Run::new(
        python,
        true,
        "pause_resume_cancel",
        "pause (1021), resume (1023), stop (1022), then each refused with 1010.",
    )
    .await;
    let p = r.connect().await;
    r.set(json!({"status": testkit::printing_status("part.gcode", 10.0)}))
        .await;
    r.unit(json!("pause"), p.pause().await);
    r.unit(json!("resume"), p.resume().await);
    r.unit(json!("stop"), p.stop().await);
    r.set(json!({"errors": {"1021": 1010, "1022": 1010, "1023": 1010}}))
        .await;
    r.unit(json!("pause"), p.pause().await);
    r.unit(json!("resume"), p.resume().await);
    r.unit(json!("stop"), p.stop().await);
    drop(p);
    out.push(r.finish().await);

    let r = Run::new(
        python,
        true,
        "upload_small",
        "3000 bytes: one PUT, then method 1046 to compare the stored size.",
    )
    .await;
    let p = r.connect().await;
    r.set(json!({"files": {"part.gcode": 3000}})).await;
    r.upload(&p, "part.gcode", 3000).await;
    drop(p);
    out.push(r.finish().await);

    let r = Run::new(python, true, "upload_multi_chunk", "2500000 bytes: three PUTs on ONE connection, then method 1046. A file name with a space and parentheses.").await;
    let p = r.connect().await;
    r.set(json!({"files": {"big part (2).gcode": 2500000, "exact.gcode": 2097152}}))
        .await;
    r.upload(&p, "big part (2).gcode", 2_500_000).await;
    r.upload(&p, "exact.gcode", 2 * MB).await;
    drop(p);
    out.push(r.finish().await);

    let r = Run::new(python, true, "upload_verify_fails", "The PUT succeeds but the size check does not: wrong size, float size, no size, not a number, error code, no answer.").await;
    let p = r.connect().await;
    r.set(json!({"files": {"short.gcode": 100, "part.gcode": 2500}}))
        .await;
    r.upload(&p, "short.gcode", 2500).await;
    for detail in [
        json!({"size": 2500.0}),
        json!({"size": 2499.8}),
        json!({"size": "2500"}),
        json!({}),
    ] {
        r.set(json!({"file_detail": detail})).await;
        r.upload(&p, "part.gcode", 2500).await;
    }
    r.set(json!({"file_detail": null})).await;
    r.upload(&p, "missing.gcode", 2500).await;
    r.set(json!({"silent": [1046]})).await;
    r.upload(&p, "short.gcode", 100).await;
    drop(p);
    out.push(r.finish().await);

    let r = Run::new(python, true, "upload_printer_refuses", "The second of three chunks is refused (HTTP 500, 429, 401, error_code 9004, 9000 with status 200, a reply that is not JSON). Nothing is retried; no 1046 request. The next upload() starts again at byte 0 on a new connection: there is no resume.").await;
    let p = r.connect().await;
    let http = |status: &str, body: &str| {
        format!(
            "HTTP/1.1 {status}\r\nContent-Length: {}\r\n\r\n{body}",
            body.len()
        )
    };
    for raw in [
        http("500 Internal Server Error", "{\"error_code\":0}"),
        http("429 Too Many Requests", ""),
        http("401 Unauthorized", ""),
        http("200 OK", "{\"error_code\":9004}"),
        http("200 OK", "{\"error_code\":9000.0}"),
        http("200 OK", "oops"),
    ] {
        r.set(json!({"http_faults": [{"at": 1, "raw": raw}]})).await;
        r.upload(&p, "part.gcode", 2_500_000).await;
    }
    r.set(json!({"http_faults": [], "files": {"part.gcode": 2500000}}))
        .await;
    r.upload(&p, "part.gcode", 2_500_000).await;
    drop(p);
    out.push(r.finish().await);

    let r = Run::new(
        python,
        true,
        "upload_disconnect",
        "The connection is lost or closed during an upload. Never reopened.",
    )
    .await;
    let p = r.connect().await;
    let ok = "HTTP/1.1 200 OK\r\nContent-Length: 16\r\n\r\n{\"error_code\":0}";
    for fault in [
        json!({"at": 0, "raw": ok, "close": true}),
        json!({"at": 0, "close": true}),
        json!({"at": 1, "close": true}),
        json!({"at": 0, "raw": "HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: 16\r\n\r\n{\"error_code\":0}", "close": true}),
        json!({"at": 0, "raw": "HTTP/1.0 200 OK\r\nContent-Length: 16\r\n\r\n{\"error_code\":0}", "close": true}),
    ] {
        r.set(json!({"http_faults": [fault]})).await;
        r.upload(&p, "part.gcode", 2_500_000).await;
    }
    r.http.down.store(true, Ordering::SeqCst);
    r.step(
        json!("test closes every new HTTP connection at once"),
        Value::Null,
    );
    r.upload(&p, "part.gcode", 3000).await;
    drop(p);
    out.push(r.finish().await);

    let r = Run::new(
        python,
        true,
        "upload_port_closed",
        "Nothing listens on the file port.",
    )
    .await;
    let dead = closed_port().await;
    let p = r
        .try_connect(CODE, json!({"http_port": dead}))
        .await
        .unwrap();
    r.upload(&p, "part.gcode", 10).await;
    r.upload(&p, "part.gcode", 0).await;
    r.upload(&p, ".hidden", 10).await;
    drop(p);
    let (name, mut v) = r.finish().await;
    replace(
        &mut v,
        &[(format!("127.0.0.1:{dead}"), "127.0.0.1:{HTTP_PORT}".into())],
    );
    out.push((name, v));

    let r = Run::new(
        python,
        true,
        "camera_snapshot",
        "snapshot() twice: one GET each, first frame, then the driver closes.",
    )
    .await;
    let p = r.connect().await;
    r.snapshot(&p).await;
    r.snapshot(&p).await;
    drop(p);
    out.push(r.finish().await);

    let r = Run::new(python, false, "camera_off_then_on", "The camera port refuses; the driver sends 1042 {\"enable\":true} and retries every 250 ms. Camera frames are not recorded (no proxy can stand in front of a closed port).").await;
    let p = r.connect().await;
    r.snapshot(&p).await;
    r.snapshot(&p).await;
    drop(p);
    out.push(r.finish().await);

    let r = Run::new(
        python,
        false,
        "camera_refused",
        "The printer refuses to turn the camera on, or accepts and the port stays closed (8 s).",
    )
    .await;
    let p = r.connect().await;
    r.set(json!({"errors": {"1042": 1009}})).await;
    r.snapshot(&p).await;
    let dead = closed_port().await;
    drop(p);
    let p = r
        .try_connect(CODE, json!({"camera_port": dead}))
        .await
        .unwrap();
    r.set(json!({"errors": {}})).await;
    r.snapshot(&p).await;
    drop(p);
    let (name, mut v) = r.finish().await;
    replace(
        &mut v,
        &[(
            format!("127.0.0.1:{dead}"),
            "127.0.0.1:{CAMERA_PORT}".into(),
        )],
    );
    out.push((name, v));

    let r = Run::new(python, true, "time_lapse", "time_lapse(\"part.gcode\"): status (1002), history (1036), render (1051), download over HTTP.").await;
    let p = r.connect().await;
    r.time_lapse(&p, "part.gcode").await;
    r.set(json!({"history": [history_job(1, "other.gcode", 2, "/other.mp4")]}))
        .await;
    r.time_lapse(&p, "part.gcode").await;
    r.set(json!({"history": [history_job(1, "part.gcode", 2, "/old.mp4"), history_job(9, "part.gcode", 1, "/new.mp4"), history_job(5, "part.gcode", 0, "")]})).await;
    r.time_lapse(&p, "part.gcode").await;
    r.set(json!({"silent": [1051]})).await;
    r.time_lapse(&p, "part.gcode").await;
    r.set(json!({"silent": [], "errors": {"1051": 1019}})).await;
    r.time_lapse(&p, "part.gcode").await;
    r.set(json!({"errors": {}, "status": {"machine_status": {"status": 12, "sub_status": 3020}}}))
        .await;
    r.time_lapse(&p, "part.gcode").await;
    r.set(json!({"status": testkit::printing_status("other.gcode", 10.0)}))
        .await;
    r.time_lapse(&p, "part.gcode").await;
    r.set(json!({"status": testkit::idle_status()})).await;
    for state in [2, 3, 7, 0] {
        r.set(json!({"history": [history_job(9, "part.gcode", state, "/new.mp4")]}))
            .await;
        r.time_lapse(&p, "part.gcode").await;
    }
    r.set(json!({"history": [{"task_name": "part.gcode"}]}))
        .await;
    r.time_lapse(&p, "part.gcode").await;
    r.time_lapse(&p, "a/b").await;
    drop(p);
    out.push(r.finish().await);

    let r = Run::new(
        python,
        true,
        "time_lapse_download",
        "How the address in the history becomes the GET request line, and the download failures.",
    )
    .await;
    let p = r.connect().await;
    for url in [
        "/local/aic_tlp/a (1).mp4",
        "  /v/spaced.mp4  ",
        "http://203.0.113.9:80/video/a%20b.mp4",
        "http://x/download?X-Token=old&file_name=/v/a%2Bb.mp4&y=1",
        "file_name=/v/c.mp4#frag",
        "/v/100%.mp4",
        "/v/q?x=1&y=ü.mp4",
        "http://host-only",
        "",
        "/gone.mp4",
        "/refused.mp4",
        "/page.mp4",
        "/empty.mp4",
    ] {
        r.set(json!({"history": [history_job(1, "part.gcode", 2, url)]}))
            .await;
        r.time_lapse(&p, "part.gcode").await;
    }
    drop(p);
    out.push(r.finish().await);

    let r = Run::new(python, true, "reconnect_after_drop", "The connection drops and the printer stays away for 4 s: Offline, backoff 1 s, 2 s, 4 s, then a new client_id and request_id. Requests while down fail at once.").await;
    let p = r.connect().await;
    r.mqtt.down.store(true, Ordering::SeqCst);
    let _ = r.mqtt.kill.send(());
    r.step(
        json!("test drops the connection and closes new ones at once"),
        Value::Null,
    );
    sleep(Duration::from_millis(200)).await;
    r.status(&p).await;
    r.unit(json!("pause"), p.pause().await);
    r.upload(&p, "part.gcode", 10).await;
    sleep(Duration::from_millis(3800)).await;
    r.mqtt.down.store(false, Ordering::SeqCst);
    r.step(json!("test lets connections through again"), Value::Null);
    sleep(Duration::from_millis(4000)).await;
    r.status(&p).await;
    drop(p);
    out.push(r.finish().await);

    let r = Run::new(python, true, "code_changed", "After a drop the broker refuses the login: requests are Refused, status() is an error rather than Offline.").await;
    let p = r.connect().await;
    let other = testkit::mini_broker(testkit::FakeCc2::new(SN), "ANOTHER").await;
    r.mqtt.target.store(other, Ordering::SeqCst);
    let _ = r.mqtt.kill.send(());
    r.step(
        json!("test drops the connection; the broker now wants another code"),
        Value::Null,
    );
    sleep(Duration::from_millis(1600)).await;
    r.status(&p).await;
    r.unit(json!("pause"), p.pause().await);
    drop(p);
    out.push(r.finish().await);

    out
}

async fn keepalive(python: bool) -> (String, Value) {
    let r = Run::new(
        python,
        true,
        "keepalive",
        "65 s idle, poll_interval_ms 60000: PINGREQ every 30 s.",
    )
    .await;
    let p = r.connect().await;
    sleep(Duration::from_secs(65)).await;
    drop(p);
    r.finish().await
}

async fn ping_lost(python: bool) -> (String, Value) {
    let r = Run::new(python, true, "ping_unanswered", "The printer goes mute. The poll (every 5 s here) times out and reports Offline while the link still counts as up; only the second unanswered PINGREQ ends the session.").await;
    let p = r
        .try_connect(CODE, json!({"poll_interval_ms": 5000}))
        .await
        .unwrap();
    r.mqtt.blackhole.store(true, Ordering::SeqCst);
    r.step(
        json!("test swallows everything the printer sends"),
        Value::Null,
    );
    sleep(Duration::from_secs(64)).await;
    drop(p);
    r.finish().await
}

// ------------------------------------------------------------------------------------------------ discovery, backoff

struct Refuses {
    start: Instant,
    seen: Arc<Mutex<Vec<u64>>>,
    /// Attempts that succeed (0-based), through the in-process transport.
    ok_at: Vec<usize>,
    inner: Arc<testkit::FakeConnector>,
    count: AtomicUsize,
}

#[async_trait]
impl MqttConnector for Refuses {
    async fn connect(&self, client_id: &str) -> Result<Box<dyn MqttConn>, ConnectError> {
        let n = self.count.fetch_add(1, Ordering::SeqCst);
        self.seen
            .lock()
            .unwrap()
            .push(self.start.elapsed().as_millis() as u64);
        if self.ok_at.contains(&n) {
            self.inner.connect(client_id).await
        } else {
            Err(ConnectError::Unreachable("no route to host".into()))
        }
    }
}

/// The session's own backoff with the production timings.
async fn backoff() -> Value {
    let start = Instant::now();
    let seen: Arc<Mutex<Vec<u64>>> = Default::default();
    let inner = testkit::FakeConnector::new(testkit::FakeCc2::new(SN));
    let cancel = tokio_util::sync::CancellationToken::new();
    // Attempt 0 succeeds, is cut at once; 1..=7 fail; 8 succeeds and is cut after 1 s.
    let conn = Arc::new(Refuses {
        start,
        seen: seen.clone(),
        ok_at: vec![0, 8],
        inner: inner.clone(),
        count: AtomicUsize::new(0),
    });
    let c = core::spawn(
        core::ActorParams {
            connector: conn,
            host: "127.0.0.1".into(),
            discovery_port: 1,
            serial: Some(SN.into()),
            timings: Timings::default(),
        },
        cancel.clone(),
    );
    let mut link = c.link();
    let mut changes = vec![];
    let end = start + Duration::from_secs(98);
    let mut kills = 0;
    loop {
        tokio::select! {
            _ = tokio::time::sleep_until(end) => break,
            r = link.changed() => {
                if r.is_err() { break }
                let now = link.borrow_and_update().clone();
                changes.push(json!({"t_ms": start.elapsed().as_millis() as u64, "link": format!("{now:?}")}));
                if now == core::Link::Up {
                    sleep(Duration::from_millis(if kills == 0 { 0 } else { 1000 })).await;
                    kills += 1;
                    inner.kill_connections();
                }
            }
        }
    }
    cancel.cancel();
    json!({"about": "Connection attempts with default timings (backoff 1 s doubling to 30 s). Attempts 0 and 8 succeed; each success is then cut. The delay is reset by every session that reached Up.",
           "attempts_ms": *seen.lock().unwrap(), "link_changes": changes})
}

async fn discovery_replies() -> Value {
    let from = IpAddr::V4(Ipv4Addr::LOCALHOST);
    let full = r#"{"id":0,"result":{"sn":"F012AB","ip":"192.168.1.50","host_name":"CC2-1","machine_model":"Centauri Carbon 2","protocol_version":"1.0.0","token_status":1,"lan_status":1}}"#;
    let inputs = [
        full,
        r#"{"result":{}}"#,
        r#"{"result":null}"#,
        r#"{"result":"x"}"#,
        r#"{"result":[]}"#,
        r#"{"result":{"sn":"a/b"}}"#,
        r#"{"result":{"sn":5,"ip":7,"protocol_version":2,"token_status":1.0,"lan_status":"1"}}"#,
        r#"{"result":{"protocol_version":1.5,"token_status":0,"lan_status":0}}"#,
        r#"{"result":{"protocol_version":null}}"#,
        r#"{"result":{"protocol_version":{"a":1}}}"#,
        r#"{"result":{"protocol_version":true}}"#,
        r#"{}"#,
        r#"[1]"#,
        "not json",
        "",
    ];
    let parsed: Vec<Value> = inputs
        .iter()
        .map(|i| {
            let out = discovery::parse_reply(i.as_bytes(), from).map(|p| {
                json!({"ip": p.ip, "serial": p.serial, "name": p.name, "machine": p.machine, "protocol": p.protocol,
                       "needs_access_code": p.needs_access_code, "lan_only": p.lan_only})
            });
            json!({"reply": i, "from": "127.0.0.1", "parsed": out})
        })
        .collect();

    let mut probes = vec![];
    let cases: Vec<(&str, Vec<&str>)> = vec![
        ("one good reply", vec![full]),
        ("junk then a good reply", vec!["junk", full]),
        (
            "a reply without a serial: the first parsable reply ends the wait",
            vec![r#"{"result":{}}"#, full],
        ),
        ("unusable serial", vec![r#"{"result":{"sn":"a/b"}}"#]),
        (
            "65 characters",
            vec![
                r#"{"result":{"sn":"AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"}}"#,
            ],
        ),
        ("silence (wait 2000 ms)", vec![]),
    ];
    for (name, replies) in cases {
        let socket = UdpSocket::bind("127.0.0.1:0").await.unwrap();
        let port = socket.local_addr().unwrap().port();
        let sent: Vec<String> = replies.iter().map(|s| s.to_string()).collect();
        let request = tokio::spawn(async move {
            let mut buf = [0u8; 512];
            let (n, from) = socket.recv_from(&mut buf).await.unwrap();
            for r in sent {
                socket.send_to(r.as_bytes(), from).await.unwrap();
            }
            sleep(Duration::from_secs(3)).await;
            buf[..n].to_vec()
        });
        let began = Instant::now();
        let r = discovery::probe_serial("127.0.0.1", port, Duration::from_millis(2000)).await;
        let took = began.elapsed().as_millis() as u64;
        let req = request.await.unwrap();
        let result = match r {
            Ok(sn) => json!({"serial": sn}),
            Err(e) => json!({"error": e.replace(&format!("UDP {port}"), "UDP {DISCOVERY_PORT}")}),
        };
        probes.push(json!({"case": name, "request_hex": hex(&req), "request_text": String::from_utf8_lossy(&req),
                           "replies": replies, "result": result, "took_ms": took}));
    }
    let unresolved = discovery::probe_serial("no-such-host.invalid", 1, Duration::from_millis(100))
        .await
        .unwrap_err();
    json!({"default_port": discovery::DISCOVERY_PORT, "parse_reply": parsed, "probe": probes, "unresolvable_host": unresolved})
}

/// Connect without a configured serial: discovery, then MQTT.
async fn discover_then_connect() -> Value {
    let r = Run::new(false, true, "discover_then_connect", "No serial in the config: unicast discovery first, then MQTT with the serial from the reply.").await;
    let socket = UdpSocket::bind("127.0.0.1:0").await.unwrap();
    let port = socket.local_addr().unwrap().port();
    let asked: Arc<Mutex<Vec<Value>>> = Default::default();
    let a = asked.clone();
    tokio::spawn(async move {
        let mut buf = [0u8; 512];
        while let Ok((n, from)) = socket.recv_from(&mut buf).await {
            let reply = json!({"id": 0, "result": {"sn": SN}}).to_string();
            a.lock().unwrap().push(
                json!({"request_text": String::from_utf8_lossy(&buf[..n]), "reply_text": reply}),
            );
            let _ = socket.send_to(reply.as_bytes(), from).await;
        }
    });
    let p = r
        .try_connect(CODE, json!({"serial": null, "discovery_port": port}))
        .await;
    drop(p);
    let (_, mut v) = r.finish().await;
    v["udp"] = Value::Array(asked.lock().unwrap().clone());
    v
}

// ------------------------------------------------------------------------------------------------ pure tables

fn map(v: &Value) -> Value {
    status_json(&codes::map_status(&DeviceId::from("dev_cc2"), v))
}

fn status_table() -> Value {
    let st = |m: Value, s: Value| json!({"machine_status": {"status": m, "sub_status": s, "exception_status": []}});
    let mut cases: Vec<(String, Value)> = vec![];
    for m in [
        -1i64, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 99,
    ] {
        cases.push((format!("machine {m}"), st(json!(m), json!(0))));
        let mut v = st(json!(m), json!(2402));
        v["print_status"] = json!({"filename": "part.gcode", "progress": 30, "current_layer": 3, "total_layer": 10,
                                   "remaining_time_sec": 60, "state": "printing"});
        v["extruder"] = json!({"temperature": 219.8, "target": 220});
        v["heater_bed"] = json!({"temperature": 60.1});
        cases.push((format!("machine {m} with job fields"), v));
    }
    let subs: Vec<i64> = (0..10000)
        .filter(|c| codes::print_sub_status(*c).is_some())
        .collect();
    for s in subs
        .iter()
        .copied()
        .chain([0, 1, 1044, 2400, 2506, 4242, -1])
    {
        let mut v = st(json!(2), json!(s));
        v["print_status"] = json!({"filename": "part.gcode", "progress": 42.5});
        cases.push((format!("printing, sub {s}"), v));
    }
    for ps in [
        json!("paused"),
        json!("complete"),
        json!("cancelled"),
        json!("stopped"),
        json!("error"),
        json!("printing"),
        json!("Paused"),
        json!(""),
        json!(7),
        Value::Null,
    ] {
        for s in [4242, 2402, 2077] {
            let mut v = st(json!(2), json!(s));
            v["print_status"] = json!({"filename": "part.gcode", "state": ps});
            cases.push((format!("print_status.state {ps}, sub {s}"), v));
        }
        let mut v = st(json!(1), json!(0));
        v["print_status"] = json!({"state": ps});
        cases.push((format!("print_status.state {ps}, machine idle"), v));
    }
    for exc in [
        json!([]),
        json!([0]),
        json!([109]),
        json!([777]),
        json!([0, 109, 1026, 5]),
        json!([108.6]),
        json!(["109"]),
        json!([null]),
        json!(109),
        Value::Null,
    ] {
        for (name, m, s) in [
            ("idle", 1, 0),
            ("printing", 2, 2402),
            ("complete", 2, 2077),
            ("stopped", 2, 2504),
            ("busy", 9, 0),
            ("emergency", 14, 0),
        ] {
            let mut v = st(json!(m), json!(s));
            v["machine_status"]["exception_status"] = exc.clone();
            v["print_status"] = json!({"filename": "part.gcode"});
            cases.push((format!("exceptions {exc}, {name}"), v));
        }
    }
    let job = |print: Value| {
        let mut v = st(json!(2), json!(2402));
        v["print_status"] = print;
        v
    };
    for (name, print) in [
        ("no filename", json!({"progress": 50, "current_layer": 1})),
        ("empty filename", json!({"filename": "", "progress": 50})),
        (
            "filename not a string",
            json!({"filename": 3, "progress": 50}),
        ),
        ("progress 0", json!({"filename": "a", "progress": 0})),
        ("progress 100", json!({"filename": "a", "progress": 100})),
        ("progress 33", json!({"filename": "a", "progress": 33})),
        ("progress 66.6", json!({"filename": "a", "progress": 66.6})),
        ("progress -5", json!({"filename": "a", "progress": -5})),
        ("progress 250", json!({"filename": "a", "progress": 250})),
        (
            "progress string",
            json!({"filename": "a", "progress": "50"}),
        ),
        (
            "negative numbers",
            json!({"filename": "a", "current_layer": -3, "total_layer": -1, "remaining_time_sec": -10}),
        ),
        (
            "fractions truncate",
            json!({"filename": "a", "current_layer": 3.9, "total_layer": 10.5, "remaining_time_sec": 59.99}),
        ),
        (
            "huge numbers saturate",
            json!({"filename": "a", "current_layer": 1e12, "total_layer": 4294967296.0, "remaining_time_sec": 1e300}),
        ),
        ("unicode filename", json!({"filename": "tête 一.gcode"})),
    ] {
        cases.push((name.into(), job(print)));
    }
    cases.push(("progress from machine_status".into(), json!({"machine_status": {"status": 2, "sub_status": 2402, "progress": 40}, "print_status": {"filename": "a"}})));
    cases.push(("print progress wins".into(), json!({"machine_status": {"status": 2, "sub_status": 2402, "progress": 40}, "print_status": {"filename": "a", "progress": 10}})));
    cases.push((
        "float codes round half away from zero".into(),
        st(json!(1.5), json!(0)),
    ));
    cases.push((
        "float codes 2.4 / 2401.5".into(),
        st(json!(2.4), json!(2401.5)),
    ));
    cases.push((
        "string codes are ignored (0)".into(),
        st(json!("2"), json!("2402")),
    ));
    cases.push(("idle hides job".into(), json!({"machine_status": {"status": 1}, "print_status": {"filename": "old.gcode", "progress": 100}, "extruder": {"temperature": 30}})));
    cases.push(("temperature not a number".into(), json!({"machine_status": {"status": 1}, "extruder": {"temperature": "30"}, "heater_bed": 5})));
    for v in [
        json!(null),
        json!({}),
        json!([]),
        json!("x"),
        json!({"machine_status": "nope"}),
        json!({"error_code": 0}),
    ] {
        cases.push((format!("garbage {v}"), v));
    }
    Value::Array(
        cases
            .into_iter()
            .map(|(name, input)| json!({"case": name, "input": input, "output": map(&input)}))
            .collect(),
    )
}

fn codes_table() -> Value {
    let state = |s: physical_types::device::PrinterState| serde_json::to_value(s).unwrap();
    let machine: Vec<Value> = (-1i64..=16)
        .map(|c| {
            let (s, l) = codes::machine_status(c);
            json!({"code": c, "state": state(s), "label": l})
        })
        .collect();
    let sub: Vec<Value> = (-1i64..100000)
        .filter_map(|c| {
            codes::print_sub_status(c)
                .map(|(s, l)| json!({"code": c, "state": state(s), "label": l}))
        })
        .collect();
    let errors: Vec<Value> = (-1i64..100000)
        .filter(|c| codes::error_text(*c) != "unknown")
        .map(|c| json!({"code": c, "text": codes::error_text(c)}))
        .collect();
    let mut classify = vec![];
    for m in -1..=16 {
        for s in [0i64, 2402, 2504] {
            for ps in [None, Some("paused")] {
                let (st, msg, cancelled) = codes::classify(m, s, ps);
                classify.push(json!({"machine": m, "sub": s, "print_state": ps, "state": state(st), "message": msg, "job_cancelled": cancelled}));
            }
        }
    }
    json!({
        "methods": {"status": codes::M_STATUS, "start": codes::M_START, "pause": codes::M_PAUSE, "stop": codes::M_STOP,
                    "resume": codes::M_RESUME, "history": codes::M_HISTORY, "camera_stream": codes::M_CAMERA_STREAM,
                    "file_detail": codes::M_FILE_DETAIL, "render_time_lapse": codes::M_RENDER_TIME_LAPSE},
        "composing_machine_status": codes::COMPOSING,
        "machine_status": machine,
        "print_sub_status": sub,
        "error_text": errors,
        "error_text_otherwise": "unknown",
        "classify": classify,
    })
}

async fn config_table() -> Value {
    let base = |extra: Value| {
        let mut v = json!({"host": "10.0.0.2", "access_code_file": "/x"});
        for (k, x) in extra.as_object().unwrap() {
            v[k] = x.clone();
        }
        v
    };
    let mut inputs = vec![
        base(json!({})),
        json!({"host": "cc2.local", "access_code_env": "CC2_CODE"}),
        base(
            json!({"serial": "F012-ab_3", "mqtt_port": 1, "http_port": 2, "discovery_port": 3, "camera_port": 4, "poll_interval_ms": 500, "request_timeout_ms": 1}),
        ),
        base(json!({"serial": null, "access_code_env": null})),
        json!({}),
        json!(null),
        json!([]),
        json!("host"),
        json!({"access_code_file": "/x"}),
        json!({"host": "h"}),
        json!({"host": "h", "access_code": "SECRET-123456", "access_code_file": "/x"}),
        base(json!({"access_code_env": "X"})),
        base(json!({"hosts": 1})),
    ];
    for host in [
        "",
        " ",
        " h",
        "h ",
        "a b",
        "a/b",
        "a\\b",
        "user@h",
        "a\tb",
        "a\u{0}b",
        "a\u{a0}b",
        "[::1]",
        "192.168.1.50",
        "a:80",
        "ü.local",
    ] {
        inputs.push(base(json!({ "host": host })));
    }
    for serial in [
        "",
        "AB/CD",
        "AB#",
        "AB+",
        "a b",
        "é",
        &"a".repeat(64),
        &"a".repeat(65),
    ] {
        inputs.push(base(json!({ "serial": serial })));
    }
    for extra in [
        json!({"host": 5}),
        json!({"host": null}),
        json!({"serial": 5}),
        json!({"access_code_file": 5}),
        json!({"mqtt_port": "1883"}),
        json!({"mqtt_port": 65536}),
        json!({"mqtt_port": -1}),
        json!({"mqtt_port": 0}),
        json!({"http_port": 1.5}),
        json!({"camera_port": null}),
        json!({"discovery_port": true}),
        json!({"poll_interval_ms": 499}),
        json!({"poll_interval_ms": 0}),
        json!({"poll_interval_ms": -1}),
        json!({"request_timeout_ms": 0}),
        json!({"request_timeout_ms": "5"}),
    ] {
        inputs.push(base(extra));
    }
    let cases: Vec<Value> = inputs
        .into_iter()
        .map(|input| match config::Cc2Config::from_json(input.clone()) {
            Ok(c) => json!({"input": input, "ok": {"host": c.host, "serial": c.serial,
                "access_code_file": c.access_code_file, "access_code_env": c.access_code_env,
                "mqtt_port": c.mqtt_port, "http_port": c.http_port, "discovery_port": c.discovery_port,
                "camera_port": c.camera_port, "poll_interval_ms": c.poll_interval_ms,
                "request_timeout_ms": c.request_timeout_ms}}),
            Err(e) => {
                let mut r = error_json(&e);
                r["input"] = input;
                r
            }
        })
        .collect();

    let dir = tempfile::tempdir().unwrap();
    let d = dir.path().display().to_string();
    let mut load = vec![];
    let files: [(&str, Option<&[u8]>); 8] = [
        ("plain", Some(b"123456\n")),
        ("padded", Some(b" \t123456\r\n\n")),
        ("inner_space", Some(b"12 34\n")),
        ("nbsp", Some("\u{a0}1234\u{3000}".as_bytes())),
        ("empty", Some(b"")),
        ("blank", Some(b"  \n")),
        ("not_utf8", Some(b"\xff\xfe")),
        ("missing", None),
    ];
    for (name, content) in files {
        let path = dir.path().join(name);
        if let Some(c) = content {
            std::fs::write(&path, c).unwrap();
        }
        let c =
            config::Cc2Config::from_json(json!({"host": "h", "access_code_file": path})).unwrap();
        let mut r = match c.load_access_code().await {
            Ok(code) => json!({"code": code.expose()}),
            Err(e) => error_json(&e),
        };
        r["file"] = json!(name);
        r["content_hex"] = json!(content.map(hex));
        load.push(r);
    }
    let c =
        config::Cc2Config::from_json(json!({"host": "h", "access_code_file": dir.path()})).unwrap();
    let mut r = error_json(&c.load_access_code().await.unwrap_err());
    r["file"] = json!("a directory");
    load.push(r);
    for (var, value) in [
        ("GOLDEN_CC2_UNSET", None),
        ("GOLDEN_CC2_EMPTY", Some("  ")),
        ("GOLDEN_CC2_SET", Some(" 654321 ")),
    ] {
        if let Some(v) = value {
            // SAFETY: called before any other thread reads the environment; names only this program uses.
            unsafe { std::env::set_var(var, v) };
        }
        let c = config::Cc2Config::from_json(json!({"host": "h", "access_code_env": var})).unwrap();
        let mut r = match c.load_access_code().await {
            Ok(code) => json!({"code": code.expose()}),
            Err(e) => error_json(&e),
        };
        r["env"] = json!(var);
        r["value"] = json!(value);
        load.push(r);
    }
    let mut out = json!({"from_json": cases, "load_access_code": load,
        "debug_of_access_code": format!("{:?}", config::AccessCode::new("x"))});
    replace(&mut out, &[(d, "{DIR}".into())]);
    out
}

async fn helpers_table() -> Value {
    let names = [
        "part.gcode",
        "part-12_a (1).gcode",
        "A+b.gcode",
        "a",
        "a.",
        "a..b",
        "-a",
        "(",
        "",
        ".hidden",
        "..",
        "a/b.gcode",
        "..\\x",
        "ä.gcode",
        "a\r\nX: y",
        "a\"b",
        "a&b",
        "a,b",
        "a\tb",
        " a",
        "a ",
        &"x".repeat(128),
        &"x".repeat(129),
    ];
    let file_names: Vec<Value> = names
        .iter()
        .map(|n| match upload::validate_file_name(n) {
            Ok(()) => json!({"name": n, "ok": true}),
            Err(e) => {
                let mut r = error_json(&e);
                r["name"] = json!(n);
                r
            }
        })
        .collect();
    let chunks: Vec<Value> = [0, 1, 17, MB - 1, MB, MB + 1, 2 * MB, 2 * MB + 5, 2_500_000]
        .iter()
        .map(|&t| json!({"total": t, "ranges": upload::chunk_ranges(t, MB)}))
        .collect();
    let md5: Vec<Value> = [0usize, 3, 3000, 2 * MB, 2_500_000]
        .iter()
        .map(|&n| json!({"len": n, "byte_i": "i % 251", "md5": upload::md5_hex(&data(n))}))
        .collect();
    let start: Vec<Value> = [(false, false), (true, false), (false, true), (true, true)]
        .iter()
        .map(|&(level_bed, time_lapse)| {
            json!({"level_bed": level_bed, "time_lapse": time_lapse,
                   "params": printer::start_params("part.gcode", &StartOptions { level_bed, time_lapse })})
        })
        .collect();
    json!({"validate_file_name": file_names, "chunk_bytes": upload::CHUNK_BYTES, "chunk_ranges": chunks, "md5": md5,
           "start_params": start, "profile": serde_json::from_str::<Value>(&serde_json::to_string(&printer::profile()).unwrap()).unwrap(),
           "device_info": {"id": "dev_cc2", "kind": "printer", "driver": printer::DRIVER_ID, "name": "cc2", "model": "Elegoo Centauri Carbon 2"}})
}

/// The HTTP reply reader of the uploader, seen through one-chunk uploads.
async fn http_reply_table() -> Value {
    let body = "{\"error_code\":0}";
    let long_header = format!(
        "HTTP/1.1 200 OK\r\nX: {}\r\nContent-Length: 0\r\n\r\n",
        "a".repeat(9000)
    );
    let mut cases: Vec<(&str, String, bool)> = vec![
        ("content length", format!("HTTP/1.1 200 OK\r\nContent-Length: 16\r\n\r\n{body}"), false),
        ("bare LF line ends", format!("HTTP/1.1 200 OK\nContent-Length: 16\n\n{body}"), false),
        ("no reason phrase, odd case, spaces", format!("HTTP/1.1 200\r\ncontent-LENGTH :  16 \r\n\r\n{body}"), false),
        ("chunked with extension and trailer", "HTTP/1.1 200 OK\r\nTransfer-Encoding: Chunked\r\n\r\n8;x=1\r\n{\"error_\r\n8\r\ncode\":0}\r\n0\r\nT: 1\r\n\r\n".into(), false),
        ("chunked wins over content length", "HTTP/1.1 200 OK\r\nContent-Length: 3\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n".into(), false),
        ("empty body", "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n".into(), false),
        ("whitespace body", "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\n \n".into(), false),
        ("close delimited", format!("HTTP/1.1 200 OK\r\n\r\n{body}"), true),
        ("no error_code", "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\n{}".into(), false),
        ("error_code string", "HTTP/1.1 200 OK\r\nContent-Length: 18\r\n\r\n{\"error_code\":\"5\"}".into(), false),
        ("JSON array", "HTTP/1.1 200 OK\r\nContent-Length: 3\r\n\r\n[1]".into(), false),
        ("not JSON", "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nOK".into(), false),
        ("status 201", "HTTP/1.1 201 Created\r\nContent-Length: 0\r\n\r\n".into(), false),
        ("status 204", "HTTP/1.1 204 No Content\r\n\r\n".into(), false),
        ("status 100", "HTTP/1.1 100 Continue\r\n\r\n".into(), false),
        ("HTTP/2", "HTTP/2 200 OK\r\n\r\n".into(), false),
        ("not HTTP", "SSH-2.0 x\r\n".into(), false),
        ("bad status", "HTTP/1.1 abc\r\n\r\n".into(), false),
        ("header without colon", "HTTP/1.1 200 OK\r\nnope\r\n\r\n".into(), false),
        ("bad content length", "HTTP/1.1 200 OK\r\nContent-Length: x\r\n\r\n".into(), false),
        ("body over 1 MiB announced", "HTTP/1.1 200 OK\r\nContent-Length: 1048577\r\n\r\n".into(), false),
        ("bad chunk size", "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nzz\r\n".into(), false),
        ("bad chunk framing", "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n1\r\nab\r\n0\r\n\r\n".into(), false),
        ("body cut short", "HTTP/1.1 200 OK\r\nContent-Length: 16\r\n\r\n{".into(), true),
        ("closed before the status line", String::new(), true),
        ("status line without newline then close", "HTTP/1.1 200 OK".into(), true),
    ];
    cases.push(("header line over 8192 bytes", long_header, false));
    let mut out = vec![];
    for (name, raw, close) in cases {
        let faults = Arc::new(Mutex::new((
            0,
            vec![json!({"at": 0, "raw": raw, "close": close})],
        )));
        let port = serve_http(faults).await;
        let mut u =
            upload::HttpUploader::new("127.0.0.1".into(), port, config::AccessCode::new(CODE));
        u.chunk_timeout = Duration::from_secs(2);
        use upload::Uploader;
        let mut r = match u.upload("a.gcode", &data(10)).await {
            Ok(_) => json!({"ok": true}),
            Err(e) => error_json(&e),
        };
        r["case"] = json!(name);
        r["reply"] = json!(raw);
        r["server_closes_after"] = json!(close);
        out.push(r);
    }
    json!({"about": "One upload of 10 bytes; the server answers with `reply`. Timeout of the chunk here: 2 s (production: 60 s).", "cases": out})
}

/// `grab_jpeg` against scripted servers.
async fn mjpeg_table() -> Value {
    let jpeg = JPEG.to_vec();
    let head = b"HTTP/1.1 200 OK\r\nContent-Type: multipart/x-mixed-replace; boundary=frame\r\n\r\n--frame\r\nContent-Type: image/jpeg\r\n".to_vec();
    let part = |extra: &str, body: &[u8]| {
        let mut b = head.clone();
        b.extend_from_slice(extra.as_bytes());
        b.extend_from_slice(b"\r\n");
        b.extend_from_slice(body);
        b
    };
    let next = b"\r\n--frame\r\nContent-Type: image/jpeg\r\n\r\n\xFF\xD8\xFF".to_vec();
    let whole = |extra: &str, body: &[u8]| {
        let mut b = part(extra, body);
        b.extend(&next);
        b
    };
    let good = whole("Content-Length: 10\r\n", &jpeg);
    let soi = find(&good, &[0xFF, 0xD8]).unwrap();
    let at = |b: &[u8], cuts: &[usize]| {
        let mut out = vec![];
        let mut last = 0;
        for &c in cuts {
            out.push(b[last..c].to_vec());
            last = c;
        }
        out.push(b[last..].to_vec());
        out
    };
    let embedded = [0xFF, 0xD8, 0xFF, 0xE1, 0xFF, 0xD9, 5, 6, 0xFF, 0xD9];
    // (name, segments sent 15 ms apart, close afterwards)
    let mut cases: Vec<(String, Vec<Vec<u8>>, bool)> = vec![
        ("one write, with length".into(), vec![good.clone()], false),
        ("without length".into(), vec![whole("", &jpeg)], false),
        (
            "one byte at a time".into(),
            good.iter().map(|b| vec![*b]).collect(),
            false,
        ),
        (
            "one byte at a time, without length".into(),
            whole("", &jpeg).iter().map(|b| vec![*b]).collect(),
            false,
        ),
        (
            "split inside the start marker".into(),
            at(&good, &[soi + 1, soi + 2]),
            false,
        ),
        (
            "split inside the length header".into(),
            at(&good, &[soi - 8]),
            false,
        ),
        (
            "split inside the end marker".into(),
            at(&good, &[soi + 9]),
            false,
        ),
        (
            "lower case and no space".into(),
            vec![whole("content-length:10\r\n", &jpeg)],
            false,
        ),
        (
            "length of a part wins over one before".into(),
            vec![{
                let mut b = b"HTTP/1.1 200 OK\r\nContent-Length: 99999\r\n\r\n--frame\r\nContent-Length: 10\r\n\r\n".to_vec();
                b.extend(&jpeg);
                b
            }],
            false,
        ),
        (
            "only the response has a length".into(),
            vec![{
                let mut b = b"HTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\n".to_vec();
                b.extend(&jpeg);
                b
            }],
            false,
        ),
        (
            "length too short".into(),
            vec![whole("Content-Length: 8\r\n", &jpeg)],
            false,
        ),
        (
            "length too long, then close".into(),
            vec![whole("Content-Length: 500\r\n", &jpeg)],
            true,
        ),
        (
            "length too long, stays open".into(),
            vec![whole("Content-Length: 500\r\n", &jpeg)],
            false,
        ),
        (
            "unparsable length falls back to the end marker".into(),
            vec![whole("Content-Length: ten\r\n", &jpeg)],
            false,
        ),
        (
            "length over 4 MiB".into(),
            vec![whole("Content-Length: 4194305\r\n", &jpeg)],
            true,
        ),
        (
            "end marker inside the data, with length".into(),
            vec![whole("Content-Length: 10\r\n", &embedded)],
            false,
        ),
        (
            "end marker inside the data, without length".into(),
            vec![whole("", &embedded)],
            false,
        ),
        (
            "cut mid frame".into(),
            vec![part("Content-Length: 10\r\n", &jpeg[..4])],
            true,
        ),
        (
            "not HTTP".into(),
            vec![b"SSH-2.0-OpenSSH_9.0\r\n".to_vec()],
            false,
        ),
        (
            "not HTTP, shorter than 12 bytes".into(),
            vec![b"nope\r\n".to_vec()],
            true,
        ),
        (
            "no HTTP header, under 12 bytes, a frame".into(),
            vec![jpeg.clone()[..].to_vec()],
            false,
        ),
        (
            "HTTP error without image".into(),
            vec![b"HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n".to_vec()],
            true,
        ),
        ("closed at once".into(), vec![], true),
        ("silent (timeout 500 ms)".into(), vec![], false),
        (
            "17000 bytes without an image".into(),
            vec![{
                let mut b = b"HTTP/1.1 200 OK\r\n\r\n".to_vec();
                b.resize(17000, b'x');
                b
            }],
            false,
        ),
    ];
    let big = 4 * MB + 32 * 1024;
    let mut huge = part("", &[0xFF, 0xD8, 0xFF]);
    huge.resize(huge.len() + big, 0x11);
    cases.push((
        "more than 4 MiB + 16 KiB without an end".into(),
        vec![huge],
        false,
    ));

    let mut out = vec![];
    for (name, segments, close) in cases {
        let l = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let port = l.local_addr().unwrap().port();
        let sent = segments.clone();
        let server = tokio::spawn(async move {
            let (mut s, _) = l.accept().await.unwrap();
            let _ = s.set_nodelay(true);
            let mut req = [0u8; 512];
            let n = s.read(&mut req).await.unwrap_or(0);
            let many = sent.len() > 20;
            for seg in sent {
                let _ = s.write_all(&seg).await;
                sleep(Duration::from_millis(if many { 2 } else { 15 })).await;
            }
            if close {
                let _ = s.shutdown().await;
            }
            sleep(Duration::from_secs(3)).await;
            req[..n].to_vec()
        });
        let timeout = if name.starts_with("silent") || name.ends_with("stays open") {
            500
        } else {
            2000
        };
        let r = camera::grab_jpeg("127.0.0.1", port, Duration::from_millis(timeout)).await;
        let request = server.await.unwrap();
        let mut e = match r {
            Ok(b) => json!({"frame_hex": hex(&b)}),
            Err(e) => error_json(&e),
        };
        replace(
            &mut e,
            &[(
                format!("127.0.0.1:{port}"),
                "127.0.0.1:{CAMERA_PORT}".into(),
            )],
        );
        e["case"] = json!(name);
        e["timeout_ms"] = json!(timeout);
        e["server_closes"] = json!(close);
        let total: usize = segments.iter().map(Vec::len).sum();
        if total > MB {
            e["segments_hex"] = json!(format!(
                "generated: the part header without a length, FF D8 FF, then {big} bytes of 0x11"
            ));
        } else if segments.len() > 20 && segments.iter().all(|s| s.len() == 1) {
            e["segments_hex"] = json!(format!("each byte on its own: {}", hex(&segments.concat())));
        } else if total > 2048 {
            e["segments_hex"] = json!(format!(
                "generated: \"HTTP/1.1 200 OK\\r\\n\\r\\n\" padded with 'x' to {total} bytes"
            ));
        } else {
            e["segments_hex"] = json!(segments.iter().map(|s| hex(s)).collect::<Vec<_>>());
        }
        e["request_text"] = json!(String::from_utf8_lossy(&request));
        out.push(e);
    }
    let closed = closed_port().await;
    let e = camera::grab_jpeg("127.0.0.1", closed, Duration::from_secs(2))
        .await
        .unwrap_err();
    let mut e = error_json(&e);
    replace(
        &mut e,
        &[(
            format!("127.0.0.1:{closed}"),
            "127.0.0.1:{CAMERA_PORT}".into(),
        )],
    );
    e["case"] = json!("closed port");
    out.push(e);
    Value::Array(out)
}

/// What each CONNACK return code becomes, and the other ways an MQTT connect fails.
async fn connect_errors_table() -> Value {
    let dir = tempfile::tempdir().unwrap();
    let file = dir.path().join("code");
    std::fs::write(&file, CODE).unwrap();
    let mut out = vec![];
    let cases: [(&str, Option<Vec<u8>>, bool); 9] = [
        ("CONNACK 1", Some(vec![0x20, 2, 0, 1]), false),
        ("CONNACK 2", Some(vec![0x20, 2, 0, 2]), false),
        ("CONNACK 3", Some(vec![0x20, 2, 0, 3]), false),
        ("CONNACK 4", Some(vec![0x20, 2, 0, 4]), false),
        ("CONNACK 5", Some(vec![0x20, 2, 0, 5]), false),
        ("CONNACK 6", Some(vec![0x20, 2, 0, 6]), false),
        ("closes without answering", Some(vec![]), true),
        ("never answers (5 s)", Some(vec![]), false),
        ("nothing listens", None, false),
    ];
    for (name, answer, close) in cases {
        let port = match answer {
            None => closed_port().await,
            Some(answer) => {
                let l = TcpListener::bind("127.0.0.1:0").await.unwrap();
                let port = l.local_addr().unwrap().port();
                tokio::spawn(async move {
                    let (mut s, _) = l.accept().await.unwrap();
                    let _ = s.read(&mut [0u8; 512]).await;
                    let _ = s.write_all(&answer).await;
                    if !close {
                        sleep(Duration::from_secs(12)).await;
                    }
                });
                port
            }
        };
        let began = Instant::now();
        let r = driver::Cc2Driver::new()
            .connect("dev_cc2".into(), "cc2".into(), json!({"host": "127.0.0.1", "serial": SN, "mqtt_port": port, "access_code_file": file}))
            .await;
        let mut e = match r {
            Ok(_) => json!({"ok": true}),
            Err(e) => error_json(&e),
        };
        replace(
            &mut e,
            &[(format!("127.0.0.1:{port}"), "127.0.0.1:{MQTT_PORT}".into())],
        );
        e["case"] = json!(name);
        e["took_ms"] = json!(began.elapsed().as_millis() as u64);
        out.push(e);
    }
    Value::Array(out)
}

async fn tables() {
    write("tables/status.json", &status_table());
    write("tables/codes.json", &codes_table());
    write("tables/config.json", &config_table().await);
    write("tables/helpers.json", &helpers_table().await);
    write("tables/http_reply.json", &http_reply_table().await);
    write("tables/mjpeg.json", &mjpeg_table().await);
    write("tables/discovery.json", &discovery_replies().await);
    write("tables/connect_errors.json", &connect_errors_table().await);
}

async fn all_scenarios(python: bool) -> Vec<(String, Value)> {
    let (quick, a, b) = tokio::join!(scenarios(python), keepalive(python), ping_lost(python));
    let mut out = quick;
    out.push(a);
    out.push(b);
    out
}

/// What must not differ between two runs: the bytes per channel, connection and direction, and the step results.
fn comparable(v: &Value) -> Value {
    let mut frames: BTreeMap<String, Vec<Value>> = BTreeMap::new();
    for f in v["frames"].as_array().unwrap() {
        let key = format!(
            "{} {} {}",
            f["channel"].as_str().unwrap(),
            f["conn"],
            f["dir"].as_str().unwrap()
        );
        let mut what = if f["closed"] == true {
            json!("closed")
        } else {
            f["decoded"].clone()
        };
        // Dropping a connection races with sending DISCONNECT.
        if what["type"] == "DISCONNECT" {
            continue;
        }
        if f["truncated"] == true {
            let o = what.as_object_mut().unwrap();
            o.shift_remove("body_len");
            o.shift_remove("body_md5");
        }
        frames.entry(key).or_default().push(what);
    }
    // Which side closes first after a killed or finished connection is a race.
    for list in frames.values_mut() {
        list.retain(|x| x != "closed");
    }
    frames.retain(|_, l| !l.is_empty());
    let mut steps = v["steps"].clone();
    for s in steps.as_array_mut().unwrap() {
        s.as_object_mut().unwrap().shift_remove("t_ms");
        if let Some(r) = s.get_mut("result").and_then(Value::as_object_mut) {
            r.shift_remove("took_ms");
        }
        // The tail of these comes from the OS and is a race (`Broken pipe` or `unexpected end of file`).
        if let Some(text) = s["result"]["error"]["text"].as_str()
            && let Some(at) = text.find("upload failed at byte ")
            && let Some(colon) = text[at..].find(": ")
        {
            let kept = text[..at + colon].to_string();
            s["result"]["error"]["text"] = json!(kept);
        }
    }
    json!({"frames": frames, "steps": steps})
}

#[tokio::main]
async fn main() {
    let mode = std::env::args().nth(1).unwrap_or_default();
    match mode.as_str() {
        "tables" => tables().await,
        "verify" => {
            let recorded = golden().join("transcripts");
            let mut bad = vec![];
            let runs = all_scenarios(true).await;
            for (name, got) in &runs {
                let want: Value = serde_json::from_str(
                    &std::fs::read_to_string(recorded.join(format!("{name}.json"))).unwrap(),
                )
                .unwrap();
                // The number of polls in these depends on timing.
                let same = if name == "status_polling" || name == "ping_unanswered" {
                    want["steps"].as_array().unwrap().len()
                        == got["steps"].as_array().unwrap().len()
                } else {
                    comparable(&want) == comparable(got)
                };
                println!("{} {name}", if same { "same" } else { "DIFF" });
                if !same {
                    let d = std::env::temp_dir().join(format!("golden-cc2-diff-{name}.json"));
                    std::fs::write(
                        &d,
                        serde_json::to_string_pretty(
                            &json!({"want": comparable(&want), "got": comparable(got)}),
                        )
                        .unwrap(),
                    )
                    .unwrap();
                    println!("     see {}", d.display());
                    bad.push(name.clone());
                }
            }
            println!(
                "{} of {} scenarios match against fake_printer.py",
                runs.len() - bad.len(),
                runs.len()
            );
            if !bad.is_empty() {
                std::process::exit(1);
            }
        }
        _ => {
            tables().await;
            let (runs, back, disc) =
                tokio::join!(all_scenarios(false), backoff(), discover_then_connect());
            for (name, v) in runs {
                write(&format!("transcripts/{name}.json"), &v);
            }
            write("transcripts/discover_then_connect.json", &disc);
            write("tables/backoff.json", &back);
        }
    }
}
