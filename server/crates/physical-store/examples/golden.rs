//! Writes `server/tests/golden/store/`: databases written by the Rust store, what it reads back, and the blob store's
//! behaviour, for the C rewrite. `cargo run --release -p physical-store --example golden` (argument: output dir).
//! Deterministic: the store stamps rows with the current time, so each row it wrote is copied, byte for byte except
//! `ts`, into a second database that the store also created.

use bytes::Bytes;
use physical_store::{EventStore, LocalBlobStore, SqliteEventStore, Store};
use physical_types::device::*;
use physical_types::event::{Actor, Event, StoredEvent};
use physical_types::filament::*;
use physical_types::printing::*;
use physical_types::*;
use rusqlite::{Connection, params};
use serde_json::{Value, json};
use std::path::{Path, PathBuf};

const T0: i64 = 1_790_000_000_000;

fn jsonl(dir: &Path, file: &str, rows: &[Value]) {
    let mut t = String::new();
    for r in rows {
        t.push_str(&r.to_string());
        t.push('\n');
    }
    std::fs::write(dir.join(file), t).unwrap();
    println!("{file}: {} lines", rows.len());
}

fn pretty(dir: &Path, file: &str, v: &Value) {
    std::fs::write(dir.join(file), serde_json::to_string_pretty(v).unwrap() + "\n").unwrap();
    println!("{file}");
}

fn id(prefix: &str, n: usize) -> String {
    format!("{prefix}_01926f0000007000800000000000{n:04x}")
}

fn text(i: usize) -> String {
    ["plain", "Häken für Müller", "quote \" back \\ slash /", "line\nbreak\ttab\r", "ctrl \u{1}\u{1f}\u{7f}", "🖨 👩‍👩‍👧 \u{2028}", "", "'; DROP TABLE events; --"][i % 8].into()
}

fn num(i: usize) -> f32 {
    [0.0, 0.4, 1.75, 12.34, 1000.0, -0.0, 1e-7, 3.4e38, 219.8, 0.1, 16777216.0, 1.0 / 3.0, 1e21, 5e-45][i % 14]
}

/// Variant `i % 19`, with contents that depend on `i`.
fn event(i: usize) -> Event {
    let full = (i / 19) % 2 == 0;
    let dev: DeviceId = id("dev", i % 3).into();
    let preq: PrintRequestId = id("preq", i % 7).into();
    let spool: SpoolId = id("spool", i % 5).into();
    let reach = PrintReach { layer: full.then_some(i as u32), total_layers: full.then_some(1000), progress: full.then_some(num(i)) };
    let blob = BlobRef { sha256: "0123456789abcdef".repeat(4), size: i as u64 * 1000, name: full.then(|| text(i)), media_type: full.then(|| "text/x.gcode".into()) };
    match i % 19 {
        0 => Event::ServerStarted { version: text(i) },
        1 => Event::DeviceRegistered { device: DeviceInfo { id: dev, kind: DeviceKind::Printer, driver: "elegoo-cc2".into(), name: text(i), model: "CC2".into() } },
        2 => Event::DeviceRemoved { device_id: dev },
        3 => Event::DeviceStateChanged { status: DeviceStatus {
            device_id: dev, state: [PrinterState::Idle, PrinterState::Printing, PrinterState::Error][i % 3], ts: Ts(T0 + i as i64),
            progress: full.then_some(num(i)), layer: full.then_some(3), total_layers: full.then_some(9), remaining_s: full.then_some(60),
            nozzle_c: full.then_some(num(i + 8)), bed_c: full.then_some(60.0), job_file: full.then(|| text(i)), job_cancelled: full && i % 3 == 0, message: full.then(|| text(i + 1)) } },
        4 => Event::PrintRequestFiled { request: PrintRequest {
            id: preq, device_id: dev, title: text(i), file_name: full.then(|| "a8-front".into()), note: text(i + 2), model: full.then(|| blob.clone()), gcode: blob,
            summary: PrintSummary { weight_g: num(i + 3), time_s: 3600, layers: 10, material: "PLA".into(), nozzle_c: 220.0, bed_c: 60.0, preset_family: "elegoo-cc2".into(),
                settings: if full { [("quality".to_string(), text(i)), ("b".to_string(), "2".to_string())].into() } else { Default::default() }, size_mm: full.then_some([num(i), 2.5, 0.2]) },
            spool_id: full.then_some(spool), time_lapse: full, state: PrintRequestState::Queued, created: Ts(T0), updated: Ts(T0), reason: full.then(|| text(i)) } },
        5 => Event::PrintRequestMoved { request_id: preq, to: [PrintRequestState::Armed, PrintRequestState::Running, PrintRequestState::Done, PrintRequestState::Cancelled][(i / 19) % 4], reason: full.then(|| text(i)), by: [Actor::Person, Actor::Agent, Actor::System][i % 3].clone() },
        6 => Event::PrintQueueReordered { order: vec![preq.clone(), id("preq", 8).into()], previous: if full { vec![preq] } else { vec![] } },
        7 => Event::PrintStartScheduled { start: ScheduledStart { device_id: dev, request_id: preq, at: Ts(T0 + 5), level_bed: full } },
        8 => Event::PrintStartUnscheduled { device_id: dev, request_id: preq, reason: text(i) },
        9 => Event::PrintProgressed { request_id: preq, reach },
        10 => Event::SpoolAdded { spool: Spool { id: spool, material: "PETG".into(), color: text(i), brand: full.then(|| "Elegoo".into()), diameter_mm: 1.75, initial_g: 1000.0, remaining_g: num(i), loaded_in: full.then_some(dev) } },
        11 => Event::SpoolLoaded { spool_id: spool, device_id: full.then_some(dev) },
        12 => Event::FilamentUsed { spool_id: spool, grams: num(i), request_id: full.then_some(preq) },
        13 => Event::PrintFilamentUsed { usage: PrintUse { request_id: preq, device_id: dev, spool_id: full.then_some(spool), reach, basis: [UseBasis::WholePrint, UseBasis::Layer, UseBasis::Progress, UseBasis::Unknown][(i / 19) % 4], grams: full.then_some(num(i)) } },
        14 => Event::SpoolWeighed { spool_id: spool, remaining_g: num(i), previous_g: num(i + 1), note: full.then(|| text(i)), by: Actor::Person },
        15 => Event::SpoolRemoved { spool_id: spool },
        16 => Event::Unknown { type_name: "from_the_future".into(), v: (i % 4) as u32, data: json!({"type": "from_the_future", "z": i, "a": [1.5, null, text(i)], "big": 18446744073709551615u64}) },
        // NaN is written as null, which this build cannot read back: the row comes back as Unknown.
        17 => Event::FilamentUsed { spool_id: spool, grams: if full { f32::NAN } else { f32::INFINITY }, request_id: None },
        _ => Event::DeviceStateChanged { status: DeviceStatus { ts: Ts(T0), ..DeviceStatus::offline(dev) } },
    }
}

fn stream(i: usize) -> StreamId {
    match i % 4 {
        0 => StreamId::Server,
        1 => StreamId::PrintRequest(id("preq", i % 3).into()),
        2 => StreamId::Device(id("dev", i % 2).into()),
        _ => StreamId::Spool(id("spool", i % 2).into()),
    }
}

/// A row as the Rust code reads it back.
fn read_back(e: &StoredEvent) -> Value {
    let mut r = json!({"seq": e.seq, "ts": e.ts.0, "stream": e.stream.key(), "type_name": e.event.type_name(),
        "unknown_v": match &e.event { Event::Unknown { v, .. } => Some(*v), _ => None },
        "body": e.event.to_json().to_string()});
    // What a client is sent. The API never sends Unknown rows (they cannot be serialized).
    if let Ok(t) = serde_json::to_string(e) {
        r["json"] = t.into();
    }
    r
}

fn seqs(rows: &[StoredEvent]) -> Vec<i64> {
    rows.iter().map(|e| e.seq).collect()
}

/// Fold the WAL into the main file, so that one file is the whole database.
fn checkpoint(path: &Path) {
    let c = Connection::open(path).unwrap();
    c.query_row("PRAGMA wal_checkpoint(TRUNCATE)", [], |_| Ok(())).unwrap();
}

/// A new database made by the store, then changed behind its back.
fn database(path: &Path, sql: &str) {
    let _ = std::fs::remove_file(path);
    drop(SqliteEventStore::open(path).unwrap());
    Connection::open(path).unwrap().execute_batch(sql).unwrap();
    checkpoint(path);
}

fn insert(ts: i64, stream: &str, ty: &str, v: i64, data: &str) -> String {
    let q = |s: &str| format!("'{}'", s.replace('\'', "''"));
    format!("INSERT INTO events (ts, stream, type, v, data) VALUES ({ts}, {}, {}, {v}, {});\n", q(stream), q(ty), q(data))
}

async fn main_db(dir: &Path, tmp: &Path) {
    let src = tmp.join("src.sqlite");
    {
        let store = SqliteEventStore::open(&src).unwrap();
        let (mut i, mut batch) = (0usize, 0usize);
        while i < 418 {
            let n = 1 + batch % 4;
            store.append(&stream(batch), (i..i + n).map(event).collect()).await.unwrap();
            i += n;
            batch += 1;
        }
        assert!(store.append(&StreamId::Server, vec![]).await.unwrap().is_empty());
    }
    let dest = dir.join("events.sqlite");
    let _ = std::fs::remove_file(&dest);
    drop(SqliteEventStore::open(&dest).unwrap());
    let mut raw = Vec::new();
    {
        let from = Connection::open(&src).unwrap();
        let mut to = Connection::open(&dest).unwrap();
        let tx = to.transaction().unwrap();
        let mut q = from.prepare("SELECT seq, ts, stream, type, v, data FROM events ORDER BY seq").unwrap();
        let mut rows = q.query([]).unwrap();
        // Rows of one append share a ts; keep that.
        let mut group = 0i64;
        let (mut batch, mut left) = (0usize, 1usize);
        while let Some(r) = rows.next().unwrap() {
            let (seq, stream, ty, v, data): (i64, String, String, i64, String) =
                (r.get(0).unwrap(), r.get(2).unwrap(), r.get(3).unwrap(), r.get(4).unwrap(), r.get(5).unwrap());
            if left == 0 {
                batch += 1;
                left = 1 + batch % 4;
                group += 1;
            }
            left -= 1;
            let ts = T0 + group * 1000;
            tx.execute("INSERT INTO events (ts, stream, type, v, data) VALUES (?1, ?2, ?3, ?4, ?5)", params![ts, stream, ty, v, data]).unwrap();
            raw.push(json!({"seq": seq, "ts": ts, "stream": stream, "type": ty, "v": v, "data": data}));
        }
        drop(rows);
        tx.commit().unwrap();
    }
    checkpoint(&dest);
    jsonl(dir, "events_raw.jsonl", &raw);

    let copy = tmp.join("read.sqlite");
    std::fs::copy(&dest, &copy).unwrap();
    let store = SqliteEventStore::open(&copy).unwrap();
    let all = store.read_all(0, usize::MAX).await.unwrap();
    jsonl(dir, "events_read.jsonl", &all.iter().map(read_back).collect::<Vec<_>>());
    let head = store.head_seq().await.unwrap();
    let mut q = Vec::new();
    for after in [i64::MIN, -5, 0, 1, 2, 99, head - 3, head - 1, head, head + 10, i64::MAX] {
        for limit in [0usize, 1, 2, 7, 100, 1000, usize::MAX] {
            let got = seqs(&store.read_all(after, limit).await.unwrap());
            // Always a run of consecutive seqs here.
            q.push(json!({"fn": "read_all", "after": after, "limit": limit.to_string(), "count": got.len(), "first": got.first(), "last": got.last()}));
        }
    }
    let mut streams: Vec<StreamId> = (0..12).map(stream).collect();
    streams.push(StreamId::Device("dev_nobody".into()));
    let mut seen = Vec::new();
    for s in streams {
        if seen.contains(&s.key()) {
            continue;
        }
        seen.push(s.key());
        for after in [0, 100, head] {
            q.push(json!({"fn": "read_stream", "stream": s.key(), "after": after, "seqs": seqs(&store.read_stream(&s, after).await.unwrap())}));
        }
    }
    q.push(json!({"fn": "head_seq", "result": head}));
    jsonl(dir, "queries.jsonl", &q);
}

async fn odd_dbs(dir: &Path, tmp: &Path) {
    let body = r#"{"type":"spool_removed","spool_id":"spool_1"}"#;
    // ---- readable, with oddities ----
    let mut sql = String::new();
    sql += &insert(1, "gizmo:1", "x", 1, "{}");
    sql += &insert(2, "server", "spool_removed", 1, body);
    sql += &insert(3, "gizmo:2", "spool_removed", 1, "not json, but the row is skipped before the body is read");
    sql += &insert(4, "nonsense", "x", -1, "{}");
    sql += &insert(5, "server", "from_the_future", 3, r#"{"type":"from_the_future", "x": [1, 2, {"y": null}], "z": "ü"}"#);
    sql += &insert(6, "server", "spool_loaded", 1, r#"{"type":"spool_loaded"}"#);
    sql += &insert(7, "server", "device_removed", 1, body);
    sql += &insert(8, "server", "spool_removed", 4294967295, body);
    sql += &insert(9, "dev:", "not_it", 7, r#"{ "type" : "nope" , "n" : 1.50 , "e" : 1E2 , "u" : "\u00fc\/", "d":1, "d":2 }"#);
    sql += &insert(10, "server", "x", 1, "[1,2]");
    sql += &insert(11, "Server", "x", 1, "{}");
    sql += &insert(12, "spool:s", "spool_removed", 1, body);
    sql += &insert(13, "gizmo:3", "x", 1, "{}");
    database(&dir.join("odd.sqlite"), &sql);
    let copy = tmp.join("odd.sqlite");
    std::fs::copy(dir.join("odd.sqlite"), &copy).unwrap();
    let store = SqliteEventStore::open(&copy).unwrap();
    let mut q = Vec::new();
    for e in store.read_all(0, 100).await.unwrap() {
        q.push(json!({"fn": "row", "row": read_back(&e)}));
    }
    for after in [0i64, 1, 2, 4, 12, 13] {
        for limit in [1usize, 2, 3, 100] {
            q.push(json!({"fn": "read_all", "after": after, "limit": limit, "seqs": seqs(&store.read_all(after, limit).await.unwrap())}));
        }
    }
    q.push(json!({"fn": "head_seq", "result": store.head_seq().await.unwrap()}));
    // Appending an Unknown row again writes its body compactly, keeping its type and v.
    let unknown: Vec<Event> = store.read_all(0, 100).await.unwrap().into_iter().map(|e| e.event).filter(|e| matches!(e, Event::Unknown { .. })).collect();
    for e in unknown {
        let type_name = e.type_name();
        match store.append(&StreamId::Server, vec![e]).await {
            Ok(a) => {
                let c = Connection::open(&copy).unwrap();
                let (ty, v, data): (String, i64, String) = c.query_row("SELECT type, v, data FROM events WHERE seq = ?1", [a[0].seq], |r| Ok((r.get(0)?, r.get(1)?, r.get(2)?))).unwrap();
                q.push(json!({"fn": "reappend", "type": ty, "v": v, "data": data}));
            }
            Err(e) => q.push(json!({"fn": "reappend", "type": type_name, "error": e.to_string()})),
        }
    }
    let empty = Event::Unknown { type_name: String::new(), v: 1, data: json!({}) };
    q.push(json!({"fn": "append_empty_type_name", "error": store.append(&StreamId::Server, vec![empty]).await.unwrap_err().to_string()}));
    drop(store);
    jsonl(dir, "odd_read.jsonl", &q);

    // ---- rows that make a read fail ----
    let mut out = Vec::new();
    for (name, bad) in [
        ("bad-json", insert(2, "server", "x", 1, "{not json")),
        ("empty-body", insert(2, "server", "x", 1, "")),
        ("negative-v", insert(2, "server", "x", -1, "{}")),
        ("huge-v", insert(2, "server", "x", 4294967296, "{}")),
        ("text-ts", "INSERT INTO events (ts, stream, type, v, data) VALUES ('soon', 'server', 'x', 1, '{}');".to_string()),
        ("blob-data", "INSERT INTO events (ts, stream, type, v, data) VALUES (2, 'server', 'x', 1, x'7b7d');".to_string()),
    ] {
        let file = format!("{name}.sqlite");
        database(&dir.join(&file), &(insert(1, "server", "spool_removed", 1, body) + &bad));
        let copy = tmp.join(&file);
        std::fs::copy(dir.join(&file), &copy).unwrap();
        let store = SqliteEventStore::open(&copy).unwrap();
        out.push(json!({"db": file,
            "read_all_0_100": store.read_all(0, 100).await.map(|r| seqs(&r)).map_err(|e| e.to_string()).map_or_else(|e| json!({"error": e}), |s| json!({"seqs": s})),
            "read_all_0_1": store.read_all(0, 1).await.map(|r| seqs(&r)).map_err(|e| e.to_string()).map_or_else(|e| json!({"error": e}), |s| json!({"seqs": s})),
            "head_seq": store.head_seq().await.unwrap()}));
    }

    // ---- versions ----
    let newer = dir.join("newer.sqlite");
    database(&newer, "PRAGMA user_version = 2;");
    let copy = tmp.join("newer.sqlite");
    std::fs::copy(&newer, &copy).unwrap();
    let e = SqliteEventStore::open(&copy).err().expect("refused").to_string();
    out.push(json!({"db": "newer.sqlite", "open_error": e}));
    jsonl(dir, "open_and_read_errors.jsonl", &out);

    // ---- schema and triggers ----
    let copy = tmp.join("triggers.sqlite");
    std::fs::copy(dir.join("odd.sqlite"), &copy).unwrap();
    let c = Connection::open(&copy).unwrap();
    let mut st = c.prepare("SELECT type, name, sql FROM sqlite_master ORDER BY rowid").unwrap();
    let objects: Vec<Value> = st.query_map([], |r| Ok(json!({"type": r.get::<_, String>(0)?, "name": r.get::<_, String>(1)?, "sql": r.get::<_, Option<String>>(2)?}))).unwrap().map(Result::unwrap).collect();
    let pragma = |name: &str| c.query_row(&format!("PRAGMA {name}"), [], |r| r.get::<_, rusqlite::types::Value>(0)).map(|v| match v {
        rusqlite::types::Value::Integer(i) => json!(i),
        rusqlite::types::Value::Text(t) => json!(t),
        other => json!(format!("{other:?}")),
    }).unwrap();
    let attempts: Vec<Value> = ["UPDATE events SET ts = 0", "DELETE FROM events", "UPDATE events SET data = data WHERE seq = 2", "DELETE FROM events WHERE seq = 2"]
        .iter().map(|sql| json!({"sql": sql, "error": c.execute(sql, []).unwrap_err().to_string()})).collect();
    pretty(dir, "schema.json", &json!({
        "user_version": pragma("user_version"), "journal_mode": pragma("journal_mode"), "page_size": pragma("page_size"),
        "sqlite_version": rusqlite::version(), "objects": objects, "append_only": attempts}));
}

fn tree(root: &Path, at: &Path, out: &mut Vec<Value>) {
    use std::os::unix::fs::PermissionsExt;
    let mut entries: Vec<PathBuf> = std::fs::read_dir(at).unwrap().map(|e| e.unwrap().path()).collect();
    entries.sort();
    for p in entries {
        let m = std::fs::metadata(&p).unwrap();
        let rel = p.strip_prefix(root).unwrap().to_string_lossy().into_owned();
        let mode = format!("{:o}", m.permissions().mode() & 0o7777);
        if m.is_dir() {
            out.push(json!({"path": rel, "dir": true, "mode": mode}));
            tree(root, &p, out);
        } else {
            out.push(json!({"path": rel, "size": m.len(), "mode": mode}));
        }
    }
}

async fn blobs(dir: &Path, tmp: &Path) {
    let root = tmp.join("data");
    let clean = |e: String| e.replace(tmp.join("data").to_str().unwrap(), "<DATA>");
    let store = Store::open(&root).unwrap();
    let mut layout_empty = Vec::new();
    tree(&root.join("blobs"), &root.join("blobs"), &mut layout_empty);

    let big: Vec<u8> = (0..100_000u32).map(|i| (i % 251) as u8).collect();
    let puts: Vec<(&str, Vec<u8>, Option<&str>, Option<&str>)> = vec![
        ("gcode", b"G28\nG1 X10\n".to_vec(), Some("part.gcode"), Some("text/x.gcode")),
        ("empty", vec![], None, None),
        ("one byte", b"x".to_vec(), None, Some("application/octet-stream")),
        ("same content, other name", b"G28\nG1 X10\n".to_vec(), Some("other.gcode"), None),
        ("binary 100000 bytes: byte i = i % 251", big, Some("müller \"1\".stl"), Some("model/stl")),
        ("abc", b"abc".to_vec(), Some("../../etc/passwd"), None),
    ];
    let mut out = Vec::new();
    for (what, data, name, media) in puts {
        let r = store.blobs.put(Bytes::from(data.clone()), name.map(Into::into), media.map(Into::into)).await.unwrap();
        let path = store.blobs.local_path(&r.sha256).await.unwrap();
        out.push(json!({"what": what, "content_hex": (data.len() <= 64).then(|| data.iter().map(|b| format!("{b:02x}")).collect::<String>()),
            "ref": serde_json::to_string(&r).unwrap(), "local_path": clean(path.display().to_string())}));
    }
    let mut layout = Vec::new();
    tree(&root.join("blobs"), &root.join("blobs"), &mut layout);

    let mut cases = Vec::new();
    let missing = "0".repeat(64);
    let upper = "A".repeat(64);
    let g = "g".repeat(64);
    let long = "0".repeat(65);
    let short = "0".repeat(63);
    let slash = format!("../{}", "0".repeat(61));
    for (label, h) in [("missing", missing.as_str()), ("empty", ""), ("short", "abc"), ("63", &short), ("65", &long), ("traversal", "../../etc/passwd"),
        ("uppercase", &upper), ("not hex", &g), ("64 with slash", &slash), ("unicode", "ü")] {
        cases.push(json!({"case": label, "hash": h,
            "get_error": clean(store.blobs.get(h).await.unwrap_err().to_string()),
            "local_path_error": clean(store.blobs.local_path(h).await.unwrap_err().to_string()),
            "exists": store.blobs.exists(h).await.unwrap()}));
    }
    // Damaged content.
    let r = store.blobs.put(Bytes::from_static(b"precious"), None, None).await.unwrap();
    let path = store.blobs.local_path(&r.sha256).await.unwrap();
    std::fs::write(&path, b"tampered!").unwrap();
    cases.push(json!({"case": "content of 'precious' overwritten with 'tampered!'", "hash": r.sha256,
        "get_error": store.blobs.get(&r.sha256).await.unwrap_err().to_string(),
        "local_path_ok": store.blobs.local_path(&r.sha256).await.is_ok(), "exists": store.blobs.exists(&r.sha256).await.unwrap()}));
    store.blobs.put(Bytes::from_static(b"precious"), None, None).await.unwrap();
    cases.push(json!({"case": "put 'precious' again repairs it", "hash": r.sha256, "get_ok": store.blobs.get(&r.sha256).await.is_ok()}));
    // A directory where the file should be.
    std::fs::remove_file(&path).unwrap();
    std::fs::create_dir(&path).unwrap();
    cases.push(json!({"case": "a directory at the blob's path", "hash": r.sha256,
        "get_error": clean(store.blobs.get(&r.sha256).await.unwrap_err().to_string()),
        "local_path_error": clean(store.blobs.local_path(&r.sha256).await.unwrap_err().to_string()),
        "exists": store.blobs.exists(&r.sha256).await.unwrap(),
        "put_error": clean(store.blobs.put(Bytes::from_static(b"precious"), None, None).await.map(|_| ()).map_err(|e| e.to_string()).err().unwrap_or_default())
            .split("/.tmp/.tmp").next().unwrap()}));
    // `.tmp` removed while running.
    std::fs::remove_dir_all(root.join("blobs/.tmp")).unwrap();
    cases.push(json!({"case": "put after .tmp was removed", "put_ok": store.blobs.put(Bytes::from_static(b"new"), None, None).await.is_ok()}));
    let file_root = tmp.join("data/file");
    std::fs::write(&file_root, b"").unwrap();
    cases.push(json!({"case": "open a blob store under a regular file", "error": clean(LocalBlobStore::open(file_root.join("blobs")).unwrap_err().to_string())}));
    cases.push(json!({"case": "Store::open on a regular file", "error": clean(Store::open(&file_root).map(|_| ()).unwrap_err().to_string())}));
    pretty(dir, "blobs.json", &json!({"data_dir_layout_after_open": ["events.sqlite", "blobs/", "blobs/.tmp/"],
        "blob_dir_after_open": layout_empty, "puts": out, "blob_dir_after_puts": layout, "cases": cases}));
}

#[tokio::main]
async fn main() {
    let dir = std::env::args().nth(1).map(PathBuf::from).unwrap_or_else(|| Path::new(env!("CARGO_MANIFEST_DIR")).join("../../tests/golden/store"));
    std::fs::create_dir_all(&dir).unwrap();
    let tmp = tempfile::tempdir().unwrap();
    main_db(&dir, tmp.path()).await;
    odd_dbs(&dir, tmp.path()).await;
    blobs(&dir, tmp.path()).await;
}
