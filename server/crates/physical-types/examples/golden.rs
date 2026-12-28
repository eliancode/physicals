//! Writes `server/tests/golden/types/`: the exact behaviour of these types, for the C rewrite.
//! Deterministic: fixed ids, timestamps and pseudo-random seed. `cargo run --release -p physical-types --example golden`
//! An argument overrides the output directory. `print-schema.json` is not written here (see the README).

use physical_types::api::v1::*;
use physical_types::api::{DeviceHealth, Health, SUPPORTED_VERSIONS, VersionsResponse};
use physical_types::device::*;
use physical_types::event::{Actor, Event, StoredEvent};
use physical_types::filament::*;
use physical_types::permissions::*;
use physical_types::printing::*;
use physical_types::*;
use serde::Serialize;
use serde::de::DeserializeOwned;
use serde_json::{Value, json};
use std::collections::{BTreeMap, BTreeSet};
use std::path::{Path, PathBuf};

fn s<T: Serialize>(x: &T) -> String {
    serde_json::to_string(x).unwrap()
}

/// `direct`: the struct serialized as the API sends it. `value`: through `serde_json::Value`, as the log stores it.
fn both<T: Serialize>(out: &mut Vec<Value>, ty: &str, name: &str, x: &T) {
    let value = serde_json::to_value(x).map(|v| v.to_string());
    out.push(match (serde_json::to_string(x), value) {
        (Ok(d), Ok(v)) => json!({"type": ty, "name": name, "direct": d, "value": v}),
        (d, v) => json!({"type": ty, "name": name,
            "direct_error": d.err().map(|e| e.to_string()), "value_error": v.err().map(|e| e.to_string())}),
    });
}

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

const T0: i64 = 1_790_000_000_000;
fn dev() -> DeviceId {
    "dev_01926f00000070008000000000000001".into()
}
fn preq() -> PrintRequestId {
    "preq_01926f00000070008000000000abc123".into()
}
fn preq2() -> PrintRequestId {
    "preq_01926f00000070008000000000000002".into()
}
fn spool_id() -> SpoolId {
    "spool_01926f00000070008000000000000003".into()
}
fn info() -> DeviceInfo {
    DeviceInfo {
        id: dev(),
        kind: DeviceKind::Printer,
        driver: "elegoo-cc2".into(),
        name: "Werkstatt \"CC2\" ü 🖨".into(),
        model: "Elegoo Centauri Carbon 2".into(),
    }
}
fn status(full: bool) -> DeviceStatus {
    DeviceStatus {
        device_id: dev(),
        state: if full { PrinterState::Printing } else { PrinterState::Offline },
        ts: Ts(T0),
        progress: full.then_some(0.4237),
        layer: full.then_some(12),
        total_layers: full.then_some(240),
        remaining_s: full.then_some(u32::MAX),
        nozzle_c: full.then_some(219.8),
        bed_c: full.then_some(60.0),
        job_file: full.then(|| "phone-stand.gcode".into()),
        job_cancelled: full,
        message: full.then(|| "filament runout\n\ttab".into()),
    }
}
fn blob(full: bool) -> BlobRef {
    BlobRef {
        sha256: "ab".repeat(32),
        size: if full { 1_234_567 } else { 0 },
        name: full.then(|| "part.gcode".into()),
        media_type: full.then(|| "text/x.gcode".into()),
    }
}
fn summary(full: bool) -> PrintSummary {
    let mut settings = BTreeMap::new();
    if full {
        for (k, v) in [("quality", "standard"), ("infill", "15%"), ("Z", "upper sorts first"), ("ä", "last")] {
            settings.insert(k.to_string(), v.to_string());
        }
    }
    PrintSummary {
        weight_g: 12.34,
        time_s: 3600,
        layers: 100,
        material: "PLA".into(),
        nozzle_c: 220.0,
        bed_c: 60.5,
        preset_family: "elegoo-cc2".into(),
        settings,
        size_mm: full.then_some([10.0, 20.5, 0.2]),
    }
}
fn request(full: bool, state: PrintRequestState) -> PrintRequest {
    PrintRequest {
        id: preq(),
        device_id: dev(),
        title: "Phone stand <v2> & \"more\"".into(),
        file_name: full.then(|| "phone-stand".into()),
        note: if full { "line1\nline2".into() } else { String::new() },
        model: full.then(|| blob(false)),
        gcode: blob(true),
        summary: summary(full),
        spool_id: full.then(spool_id),
        time_lapse: full,
        state,
        created: Ts(T0),
        updated: Ts(T0 + 1),
        reason: full.then(|| "bed not clear".into()),
    }
}
fn spool(full: bool) -> Spool {
    Spool {
        id: spool_id(),
        material: "PLA-CF".into(),
        color: "black".into(),
        brand: full.then(|| "Elegoo".into()),
        diameter_mm: 1.75,
        initial_g: 1000.0,
        remaining_g: if full { 987.6 } else { 0.1 },
        loaded_in: full.then(dev),
    }
}
fn reach(full: bool) -> PrintReach {
    PrintReach { layer: full.then_some(5), total_layers: full.then_some(50), progress: full.then_some(0.1) }
}
fn usage(full: bool, basis: UseBasis) -> PrintUse {
    PrintUse {
        request_id: preq(),
        device_id: dev(),
        spool_id: full.then(spool_id),
        reach: reach(full),
        basis,
        grams: full.then_some(3.3),
    }
}
fn scheduled() -> ScheduledStart {
    ScheduledStart { device_id: dev(), request_id: preq(), at: Ts(T0 + 3_600_000), level_bed: true }
}

const STATES: [PrintRequestState; 9] = {
    use PrintRequestState::*;
    [Drafted, Queued, Armed, Running, Done, Failed, Declined, Cancelled, Expired]
};
const CAPS: [Capability; 12] = {
    use Capability::*;
    [ReadWorkspace, WriteWorkspace, RunCad, Slice, Simulate, ReadDevices, RequestPrint, ManageFilament, StartPrint, Camera, Feedback, Memory]
};
const BASES: [UseBasis; 4] = [UseBasis::WholePrint, UseBasis::Layer, UseBasis::Progress, UseBasis::Unknown];
const ACTORS: [Actor; 3] = [Actor::Person, Actor::Agent, Actor::System];
const PSTATES: [PrinterState; 8] = {
    use PrinterState::*;
    [Offline, Idle, Preparing, Printing, Paused, Finished, Error, Busy]
};

fn events() -> Vec<(String, Event)> {
    let mut v: Vec<(String, Event)> = Vec::new();
    let mut add = |n: &str, e: Event| v.push((n.to_string(), e));
    add("server_started", Event::ServerStarted { version: "0.1.0".into() });
    add("device_registered", Event::DeviceRegistered { device: info() });
    add("device_removed", Event::DeviceRemoved { device_id: dev() });
    add("device_state_changed/full", Event::DeviceStateChanged { status: status(true) });
    add("device_state_changed/absent", Event::DeviceStateChanged { status: status(false) });
    add("print_request_filed/full", Event::PrintRequestFiled { request: request(true, PrintRequestState::Queued) });
    add("print_request_filed/absent", Event::PrintRequestFiled { request: request(false, PrintRequestState::Drafted) });
    for (i, to) in STATES.into_iter().enumerate() {
        add(&format!("print_request_moved/{i}"), Event::PrintRequestMoved {
            request_id: preq(), to, reason: (i % 2 == 0).then(|| "why".into()), by: ACTORS[i % 3].clone() });
    }
    add("print_queue_reordered/full", Event::PrintQueueReordered { order: vec![preq(), preq2()], previous: vec![preq2(), preq()] });
    add("print_queue_reordered/empty", Event::PrintQueueReordered { order: vec![], previous: vec![] });
    add("print_start_scheduled", Event::PrintStartScheduled { start: scheduled() });
    add("print_start_unscheduled", Event::PrintStartUnscheduled { device_id: dev(), request_id: preq(), reason: "moved".into() });
    add("print_progressed/full", Event::PrintProgressed { request_id: preq(), reach: reach(true) });
    add("print_progressed/absent", Event::PrintProgressed { request_id: preq(), reach: reach(false) });
    add("spool_added/full", Event::SpoolAdded { spool: spool(true) });
    add("spool_added/absent", Event::SpoolAdded { spool: spool(false) });
    add("spool_loaded/full", Event::SpoolLoaded { spool_id: spool_id(), device_id: Some(dev()) });
    add("spool_loaded/absent", Event::SpoolLoaded { spool_id: spool_id(), device_id: None });
    add("filament_used/full", Event::FilamentUsed { spool_id: spool_id(), grams: 12.7, request_id: Some(preq()) });
    add("filament_used/absent", Event::FilamentUsed { spool_id: spool_id(), grams: 0.0, request_id: None });
    add("filament_used/nan", Event::FilamentUsed { spool_id: spool_id(), grams: f32::NAN, request_id: None });
    for (i, b) in BASES.into_iter().enumerate() {
        add(&format!("print_filament_used/{i}/full"), Event::PrintFilamentUsed { usage: usage(true, b) });
        add(&format!("print_filament_used/{i}/absent"), Event::PrintFilamentUsed { usage: usage(false, b) });
    }
    add("spool_weighed/full", Event::SpoolWeighed { spool_id: spool_id(), remaining_g: 512.3, previous_g: 600.0, note: Some("weighed".into()), by: Actor::Person });
    add("spool_weighed/absent", Event::SpoolWeighed { spool_id: spool_id(), remaining_g: 1e-7, previous_g: 3.4e38, note: None, by: Actor::Agent });
    add("spool_removed", Event::SpoolRemoved { spool_id: spool_id() });
    add("unknown", Event::Unknown { type_name: "from_the_future".into(), v: 3, data: json!({"type": "from_the_future", "z": 1, "a": [1.5, null, true]}) });
    v
}

fn streams() -> Vec<StreamId> {
    vec![StreamId::Server, StreamId::PrintRequest(preq()), StreamId::Device(dev()), StreamId::Spool(spool_id())]
}

/// Parse `input` as `T`, as `serde_json::from_str` does (request bodies and files are read this way).
fn dec<T: Serialize + DeserializeOwned>(out: &mut Vec<Value>, ty: &str, input: &str) {
    out.push(match serde_json::from_str::<T>(input) {
        Ok(x) => json!({"type": ty, "input": input, "ok": true, "output": s(&x)}),
        Err(e) => json!({"type": ty, "input": input, "ok": false, "error": e.to_string()}),
    });
}
/// The same for types that are only `Deserialize` + `Debug`-less bodies; all v1 bodies are both ways.
fn without(obj: &str, key: &str) -> String {
    let mut v: Value = serde_json::from_str(obj).unwrap();
    v.as_object_mut().unwrap().shift_remove(key);
    v.to_string()
}
fn with(obj: &str, key: &str, val: Value) -> String {
    let mut v: Value = serde_json::from_str(obj).unwrap();
    v.as_object_mut().unwrap().insert(key.to_string(), val);
    v.to_string()
}
/// Every field removed, nulled and given a wrong type, plus an extra field.
fn mutate<T: Serialize + DeserializeOwned>(out: &mut Vec<Value>, ty: &str, x: &T) {
    let full = s(x);
    dec::<T>(out, ty, &full);
    dec::<T>(out, ty, &with(&full, "zzz_extra", json!({"a": 1})));
    let keys: Vec<String> = serde_json::from_str::<Value>(&full).unwrap().as_object().unwrap().keys().cloned().collect();
    for k in &keys {
        dec::<T>(out, ty, &without(&full, k));
        dec::<T>(out, ty, &with(&full, k, Value::Null));
        dec::<T>(out, ty, &with(&full, k, json!({"wrong": true})));
    }
}

fn row(out: &mut Vec<Value>, type_name: &str, v: u32, data: &str) {
    let parsed: Value = serde_json::from_str(data).unwrap();
    let e = Event::decode(type_name, v, parsed);
    let mut r = json!({"type_name": type_name, "v": v, "data": data,
        "unknown": matches!(e, Event::Unknown { .. }),
        "out_type_name": e.type_name(), "out_stored": e.to_json().to_string()});
    match serde_json::to_string(&e) {
        Ok(d) => r["out_direct"] = d.into(),
        Err(x) => r["out_direct_error"] = x.to_string().into(),
    }
    // Why it is Unknown (not observable through the server; the error `decode` throws away).
    if let Err(x) = serde_json::from_str::<Event>(data) {
        r["serde_error"] = x.to_string().into();
    }
    out.push(r);
}

struct Rng(u64);
impl Rng {
    fn next(&mut self) -> u64 {
        self.0 ^= self.0 << 13;
        self.0 ^= self.0 >> 7;
        self.0 ^= self.0 << 17;
        self.0
    }
}

fn numbers(dir: &Path) {
    let mut rng = Rng(0x9E3779B97F4A7C15);
    let mut f64s: Vec<u64> = Vec::new();
    let mut f32s: Vec<u32> = Vec::new();
    let special64 = [0.0, -0.0, 1.0, -1.0, 2.0, 10.0, 100.0, 1000.0, 123456789.0, 0.1, 0.2, 0.3, 1.5, 1.0 / 3.0,
        std::f64::consts::PI, 5e-324, 1e-323, 2.225073858507201e-308, 2.2250738585072014e-308, f64::MAX, f64::MIN,
        f64::EPSILON, 9007199254740991.0, 9007199254740992.0, 9007199254740994.0, 18446744073709551615.0,
        9223372036854775807.0, 100.5, 220.0, 0.4000000059604645, f64::INFINITY, f64::NEG_INFINITY, f64::NAN, -f64::NAN];
    f64s.extend(special64.iter().map(|x: &f64| x.to_bits()));
    for e in -30..=30 {
        for m in ["1", "1.5", "9.999999999999999", "1.2345678901234567"] {
            f64s.push(format!("{m}e{e}").parse::<f64>().unwrap().to_bits());
        }
    }
    for e in [-324i32, -310, -308, -100, -99, 99, 100, 101, 300, 308] {
        f64s.push(format!("1e{e}").parse::<f64>().unwrap().to_bits());
    }
    for _ in 0..200 {
        f64s.push(rng.next());
    }
    for _ in 0..50 {
        f64s.push(rng.next() & 0x800F_FFFF_FFFF_FFFF); // subnormals
    }
    for _ in 0..100 {
        f64s.push(((rng.next() % 1_000_000) as f64 / 1000.0).to_bits());
    }
    let special32: [f32; 26] = [0.0, -0.0, 1.0, -1.0, 100.0, 0.1, 0.2, 0.4, 1.75, 220.0, 219.8, 1.0 / 3.0,
        std::f32::consts::PI, f32::MAX, f32::MIN, f32::MIN_POSITIVE, f32::EPSILON, 1e-45, 16777216.0, 16777218.0,
        33554432.0, 4294967296.0, f32::INFINITY, f32::NEG_INFINITY, f32::NAN, 8589973000.0];
    f32s.extend(special32.iter().map(|x| x.to_bits()));
    for e in -45..=38 {
        for m in ["1", "1.5", "9.9999999", "1.2345678"] {
            let x: f32 = format!("{m}e{e}").parse().unwrap();
            f32s.push(x.to_bits());
        }
    }
    for _ in 0..300 {
        f32s.push(rng.next() as u32);
    }
    for _ in 0..50 {
        f32s.push(rng.next() as u32 & 0x807F_FFFF);
    }
    for _ in 0..150 {
        f32s.push(((rng.next() % 1_000_000) as f32 / 1000.0).to_bits());
    }
    let r64: Vec<Value> = f64s.iter().map(|&b| {
        let x = f64::from_bits(b);
        json!([format!("{b:016x}"), s(&x), serde_json::to_value(x).unwrap().to_string()])
    }).collect();
    jsonl(dir, "f64.jsonl", &r64);
    let r32: Vec<Value> = f32s.iter().map(|&b| {
        let x = f32::from_bits(b);
        json!([format!("{b:08x}"), s(&x), serde_json::to_value(x).unwrap().to_string()])
    }).collect();
    jsonl(dir, "f32.jsonl", &r32);

    let ints: Vec<Value> = [0i128, 1, -1, 4294967295, 4294967296, i64::MAX as i128, i64::MIN as i128, u64::MAX as i128]
        .iter().map(|&i| {
            let t = i.to_string();
            json!([t, serde_json::from_str::<Value>(&t).unwrap().to_string()])
        }).collect();
    jsonl(dir, "integers.jsonl", &ints);

    // Reading numbers. serde_json is built WITHOUT `float_roundtrip`: not always correctly rounded.
    let mut texts: Vec<String> = ["0", "-0", "-0.0", "0e0", "1e0", "1E+2", "1e-2", "100", "1.0", "18446744073709551615",
        "18446744073709551616", "-9223372036854775808", "-9223372036854775809", "123456789012345678901234567890",
        "0.1000000000000000055511151231257827021181583404541015625", "2.2250738585072011e-308",
        "2.2250738585072014e-308", "4.9e-324", "2e-324", "1e-400", "1e400", "-1e400", "1.7976931348623157e308",
        "1.7976931348623159e308", "0.000000000000000000000000000000000000000000001", "3.4028235e38", "3.4028236e38",
        "1e39", "16777217", "0.4000000059604645", "9007199254740993", "1.00000000000000011102230246251565404236316680908203125",
        "7.2057594037927933e16", "1e23", "8.589973e9"].iter().map(|x| x.to_string()).collect();
    for _ in 0..400 {
        let digits = 15 + rng.next() % 12;
        let mut t = format!("{}.", 1 + rng.next() % 9);
        for _ in 0..digits {
            t.push(char::from(b'0' + (rng.next() % 10) as u8));
        }
        let exp = (rng.next() % 80) as i64 - 40;
        texts.push(format!("{t}e{exp}"));
    }
    let mut differs = 0;
    let parsed: Vec<Value> = texts.iter().map(|t| match serde_json::from_str::<f64>(t) {
        Ok(x) => {
            if t.parse::<f64>().unwrap().to_bits() != x.to_bits() {
                differs += 1;
            }
            let f: f32 = serde_json::from_str(t).unwrap();
            json!({"input": t, "f64_bits": format!("{:016x}", x.to_bits()), "f32_bits": format!("{:08x}", f.to_bits()),
                "value": serde_json::from_str::<Value>(t).unwrap().to_string()})
        }
        Err(e) => json!({"input": t, "error": e.to_string()}),
    }).collect();
    println!("number_parse: {differs} inputs differ from correct rounding");
    jsonl(dir, "number_parse.jsonl", &parsed);
}

fn hex(b: &[u8]) -> String {
    b.iter().map(|b| format!("{b:02x}")).collect()
}

fn strings(dir: &Path) {
    let mut out = Vec::new();
    let mut texts: Vec<String> = (0u32..=0x20).chain([0x22, 0x27, 0x2f, 0x5c, 0x7e, 0x7f, 0x80, 0x9f, 0xa0, 0xfc, 0x7ff,
        0x800, 0x2028, 0x2029, 0xd7ff, 0xe000, 0xfeff, 0xfffd, 0xfffe, 0xffff, 0x10000, 0x1f5a8, 0x10ffff])
        .map(|c| format!("a{}b", char::from_u32(c).unwrap())).collect();
    texts.extend(["", "plain", "\"\\/\u{8}\u{c}\n\r\t", "👩‍👩‍👧 ü é", "</script>"].map(String::from));
    for t in &texts {
        out.push(json!({"utf8_hex": hex(t.as_bytes()), "encoded": s(t)}));
    }
    jsonl(dir, "strings_encode.jsonl", &out);

    let inputs: [&[u8]; 34] = [br#""\u0041""#, br#""\u00e9""#, br#""\u00E9""#, br#""\/""#, br#""\b\f\n\r\t\"\\""#,
        br#""\u0000""#, br#""\u007f""#, br#""\ud83d\udda8""#, br#""\uD83D\uDDA8""#, br#""\ud800""#, br#""\udc00""#,
        br#""\udfff""#, br#""\ud800x""#, br#""\ud800\n""#, br#""\ud800\u0041""#, br#""\ud800\ud800""#,
        br#""\udc00\ud800""#, br#""\u12""#, br#""\u123g""#, br#""\uzzzz""#, br#""\x41""#, br#""\'""#,
        br#""\"#, br#""abc"#, b"\"a\nb\"", b"\"a\tb\"", b"\"a\x00b\"", b"\"a\x7fb\"", b"\"\xff\"", b"\"\xc0\xaf\"",
        b"\"\xed\xa0\x80\"", b"\"\xe2\x82\"", b"\"\xf4\x90\x80\x80\"", b"\"\xf0\x9f\x96\xa8\""];
    let mut out = Vec::new();
    for i in inputs {
        let mut r = json!({"input_hex": hex(i)});
        match serde_json::from_slice::<String>(i) {
            Ok(x) => r["string_hex"] = hex(x.as_bytes()).into(),
            Err(e) => r["string_error"] = e.to_string().into(),
        }
        match serde_json::from_slice::<Value>(i) {
            Ok(x) => r["value"] = x.to_string().into(),
            Err(e) => r["value_error"] = e.to_string().into(),
        }
        out.push(r);
    }
    jsonl(dir, "strings_decode.jsonl", &out);
}

fn parse_errors(dir: &Path) {
    let mut docs: Vec<Vec<u8>> = ["", " ", "\n\n", "{", "}", "[", "]", "[1,", "[1,]", "[,1]", "[1 2]", "{\"a\"}", "{\"a\":}",
        "{\"a\":1,}", "{,}", "{a:1}", "{'a':1}", "{\"a\" 1}", "{\"a\":1 \"b\":2}", "{1:2}", "nul", "tru", "falsy", "nulll",
        "True", "NaN", "Infinity", "-Infinity", "01", "1.", ".1", "+1", "-", "--1", "1e", "1e+", "0x10", "1,000", "\"abc",
        "{\"a\":1}x", "{} {}", "[] ,", "1 2", "// c\n1", "/*c*/1", "\u{feff}{}", "\n  {\n  \"a\": bad\n}", "[\"ü\", x]",
        "{\"a\":1e999}", "{\"a\":1,\"a\":2}", "{\"b\":1,\"a\":2,\"b\":3}", " \t\r\n[1] \n", "\u{c}1", "{\"\":{}}",
        "-01", "[-]", "{\"a\":\"\u{1}\"}"].iter().map(|x| x.as_bytes().to_vec()).collect();
    for depth in [127, 128, 129, 200] {
        docs.push(format!("{}{}", "[".repeat(depth), "]".repeat(depth)).into_bytes());
        docs.push(format!("{}1{}", "{\"a\":".repeat(depth), "}".repeat(depth)).into_bytes());
    }
    let out: Vec<Value> = docs.iter().map(|d| {
        let mut r = match std::str::from_utf8(d) {
            Ok(t) => json!({"input": t}),
            Err(_) => json!({"input_hex": hex(d)}),
        };
        match serde_json::from_slice::<Value>(d) {
            Ok(v) => {
                r["ok"] = true.into();
                r["output"] = v.to_string().into();
            }
            Err(e) => {
                r["ok"] = false.into();
                r["error"] = e.to_string().into();
                r["line"] = e.line().into();
                r["column"] = e.column().into();
            }
        }
        r
    }).collect();
    jsonl(dir, "parse_errors.jsonl", &out);
}

fn main() {
    let dir = std::env::args().nth(1).map(PathBuf::from).unwrap_or_else(|| {
        Path::new(env!("CARGO_MANIFEST_DIR")).join("../../tests/golden/types")
    });
    std::fs::create_dir_all(&dir).unwrap();

    // ---- encoding ----
    let mut out = Vec::new();
    for (name, e) in events() {
        let mut r = json!({"name": name, "type_name": e.type_name(), "v": match &e { Event::Unknown { v, .. } => *v, _ => e.version() }, "stored": e.to_json().to_string()});
        match serde_json::to_string(&e) {
            Ok(d) => r["direct"] = d.into(),
            Err(x) => r["direct_error"] = x.to_string().into(),
        }
        out.push(r);
    }
    jsonl(&dir, "events.jsonl", &out);

    let mut out = Vec::new();
    for (i, (name, event)) in events().into_iter().enumerate() {
        let x = StoredEvent { seq: i as i64 + 1, ts: Ts(T0 + i as i64), stream: streams()[i % 4].clone(), event };
        both(&mut out, "StoredEvent", &name, &x);
    }
    jsonl(&dir, "stored_events.jsonl", &out);

    let mut o = Vec::new();
    for full in [true, false] {
        let n = if full { "full" } else { "absent" };
        both(&mut o, "DeviceInfo", n, &info());
        both(&mut o, "DeviceStatus", n, &status(full));
        both(&mut o, "BlobRef", n, &blob(full));
        both(&mut o, "PrintSummary", n, &summary(full));
        both(&mut o, "PrintRequest", n, &request(full, PrintRequestState::Queued));
        both(&mut o, "Spool", n, &spool(full));
        both(&mut o, "PrintReach", n, &reach(full));
        both(&mut o, "PrinterProfile", n, &PrinterProfile {
            bed_mm: [256.0, 256.0, 256.0],
            bed_origin: if full { [-110.0, -110.0] } else { [0.0, -0.0] },
            nozzle_mm: 0.4,
            preset_family: "elegoo-cc2".into(),
            materials: if full { vec!["PLA".into(), "PETG".into()] } else { vec![] },
            time_lapse: full,
        });
        let entries = [
            SpoolChange::Added { initial_g: 1000.0 },
            SpoolChange::Loaded { device_id: dev() },
            SpoolChange::Unloaded,
            SpoolChange::Print {
                request_id: full.then(preq), title: full.then(|| "t".into()), grams: full.then_some(3.1),
                recalculated_g: full.then_some(3.25), basis: full.then_some(UseBasis::Layer), reach: full.then(|| reach(true)),
            },
            SpoolChange::Weighed { previous_g: 100.0, note: full.then(|| "n".into()), by: Actor::Person },
            SpoolChange::Removed,
        ].into_iter().map(|change| SpoolEntry { ts: Ts(T0), change, remaining_g: 99.9 }).collect::<Vec<_>>();
        both(&mut o, "SpoolHistory", n, &SpoolHistory { spool: spool(full), entries, recalculated_g: 98.7, unknown_prints: 2 });
    }
    for (i, state) in PSTATES.into_iter().enumerate() {
        let mut st = status(false);
        st.state = state;
        both(&mut o, "DeviceStatus", &format!("state/{i}"), &st);
    }
    for (i, state) in STATES.into_iter().enumerate() {
        both(&mut o, "PrintRequestState", &format!("{i}"), &state);
    }
    for (i, b) in BASES.into_iter().enumerate() {
        both(&mut o, "UseBasis", &format!("{i}"), &b);
        both(&mut o, "PrintUse", &format!("{i}"), &usage(true, b));
    }
    for (i, a) in ACTORS.into_iter().enumerate() {
        both(&mut o, "Actor", &format!("{i}"), &a);
    }
    for (i, st) in streams().into_iter().enumerate() {
        both(&mut o, "StreamId", &format!("{i}"), &st);
    }
    both(&mut o, "ScheduledStart", "full", &scheduled());
    jsonl(&dir, "types.jsonl", &o);

    // ---- API bodies ----
    let mut o = Vec::new();
    both(&mut o, "VersionsResponse", "full", &VersionsResponse { server_version: "0.1.0".into(), supported: SUPPORTED_VERSIONS.iter().map(|x| x.to_string()).collect() });
    for full in [true, false] {
        let n = if full { "full" } else { "absent" };
        both(&mut o, "Health", n, &Health {
            ok: true, server_version: "0.1.0".into(), uptime_s: 42, event_seq: 7,
            devices: if full { vec![DeviceHealth { device_id: dev(), name: "CC2".into(), reachable: false }] } else { vec![] },
            print_requests_waiting: 3, disk_free_bytes: full.then_some(u64::MAX), warnings: if full { vec!["worker python is missing".into()] } else { vec![] },
        });
        both(&mut o, "DeviceView", n, &DeviceView { info: info(), status: status(full) });
        both(&mut o, "StartPrint", n, &StartPrint { bed_clear: true, filament_loaded: full, level_bed: full });
        both(&mut o, "AddSpool", n, &AddSpool { material: "PLA".into(), color: "red".into(), brand: full.then(|| "b".into()), diameter_mm: full.then_some(2.85), initial_g: 750.0 });
        both(&mut o, "SetSpoolWeight", n, &SetSpoolWeight { remaining_g: 123.4, note: full.then(|| "weighed".into()) });
        both(&mut o, "QueueView", n, &QueueView {
            queue: if full { vec![request(true, PrintRequestState::Queued)] } else { vec![] },
            active: if full { vec![request(false, PrintRequestState::Running)] } else { vec![] },
            scheduled: if full { vec![scheduled()] } else { vec![] },
            on_printer: if full { vec![preq()] } else { vec![] },
        });
        both(&mut o, "DeviceAvailability", n, &DeviceAvailability {
            device_id: dev(), state: PrinterState::Idle, available: full,
            current: full.then(|| request(false, PrintRequestState::Armed)), next: full.then(|| request(true, PrintRequestState::Queued)),
            queued: 1, loaded_spool: full.then(|| spool(true)), attention: full.then(|| "offline".into()),
        });
        both(&mut o, "SpoolList", n, &SpoolList { spools: if full { vec![spool(true), spool(false)] } else { vec![] } });
    }
    both(&mut o, "StreamMessage", "event", &StreamMessage::Event { event: StoredEvent { seq: 1, ts: Ts(T0), stream: StreamId::Server, event: Event::ServerStarted { version: "1".into() } } });
    both(&mut o, "StreamMessage", "device_status", &StreamMessage::DeviceStatus { status: status(true) });
    both(&mut o, "StreamMessage", "lagged", &StreamMessage::Lagged { missed: u64::MAX });
    both(&mut o, "ApiError", "full", &ApiError { error: "bed_clear must be true".into(), code: "invalid".into() });
    jsonl(&dir, "api.jsonl", &o);

    // ---- decoding typed values ----
    let mut d = Vec::new();
    mutate(&mut d, "StartPrint", &StartPrint { bed_clear: true, filament_loaded: true, level_bed: true });
    mutate(&mut d, "AddSpool", &AddSpool { material: "PLA".into(), color: "red".into(), brand: Some("b".into()), diameter_mm: Some(1.75), initial_g: 750.0 });
    mutate(&mut d, "SetSpoolWeight", &SetSpoolWeight { remaining_g: 1.5, note: Some("x".into()) });
    mutate(&mut d, "DeviceInfo", &info());
    mutate(&mut d, "DeviceStatus", &status(true));
    mutate(&mut d, "PrintRequest", &request(true, PrintRequestState::Queued));
    mutate(&mut d, "PrintSummary", &summary(true));
    mutate(&mut d, "BlobRef", &blob(true));
    mutate(&mut d, "Spool", &spool(true));
    mutate(&mut d, "PrintUse", &usage(true, UseBasis::Layer));
    mutate(&mut d, "PrintReach", &reach(true));
    mutate(&mut d, "ScheduledStart", &scheduled());
    mutate(&mut d, "AutoPermissions", &AutoPermissions { mode: PermissionMode::Plan, extra: [Capability::Camera].into() });
    mutate(&mut d, "PrinterProfile", &PrinterProfile { bed_mm: [1.0, 2.0, 3.0], bed_origin: [-1.0, 0.0], nozzle_mm: 0.4, preset_family: "p".into(), materials: vec!["PLA".into()], time_lapse: true });
    for i in ["\"queued\"", "\"awaiting_review\"", "\"approved\"", "\"Queued\"", "\"nope\"", "\"\"", "1", "null", "{\"queued\":null}", "{\"queued\":1}"] {
        dec::<PrintRequestState>(&mut d, "PrintRequestState", i);
    }
    for i in ["{\"kind\":\"person\"}", "{\"kind\":\"agent\",\"x\":1}", "{\"kind\":\"system\"}", "{\"kind\":\"robot\"}", "{}", "\"person\"", "[\"person\"]"] {
        dec::<Actor>(&mut d, "Actor", i);
    }
    for i in ["{\"kind\":\"server\"}", "{\"kind\":\"server\",\"id\":null}", "{\"kind\":\"server\",\"id\":\"x\"}", "{\"kind\":\"device\",\"id\":\"dev_1\"}",
        "{\"id\":\"dev_1\",\"kind\":\"device\"}", "{\"kind\":\"device\"}", "{\"kind\":\"device\",\"id\":5}", "{\"kind\":\"print_request\",\"id\":\"\"}",
        "{\"kind\":\"gizmo\",\"id\":\"1\"}", "{\"kind\":\"server\",\"x\":1}", "{}", "\"server\""] {
        dec::<StreamId>(&mut d, "StreamId", i);
    }
    for (ty, i) in [("DeviceId", "\"dev_1\""), ("DeviceId", "\"\""), ("DeviceId", "\"spool_1\""), ("DeviceId", "\"not an id 🖨\""), ("DeviceId", "1"), ("DeviceId", "null"), ("DeviceId", "[\"a\"]")] {
        dec::<DeviceId>(&mut d, ty, i);
    }
    for i in ["5", "-5", "5.0", "1e3", "\"5\"", "9223372036854775807", "9223372036854775808", "null"] {
        dec::<Ts>(&mut d, "Ts", i);
    }
    for i in ["0", "4294967295", "4294967296", "-1", "1.0", "1e2", "\"1\"", "-0"] {
        dec::<u32>(&mut d, "u32", i);
    }
    for i in ["1", "-1", "1.5", "1e39", "null", "\"1\"", "true", "18446744073709551616"] {
        dec::<f32>(&mut d, "f32", i);
    }
    for i in ["[1,2,0.5]", "[1,2]", "[1,2,0.5,4]", "{}", "[]", "{\"layer\":1,\"layer\":2}"] {
        dec::<PrintReach>(&mut d, "PrintReach", i);
    }
    for i in ["[true,true]", "[true,true,true]", "{\"bed_clear\":true,\"filament_loaded\":true,\"bed_clear\":false}", "{\"bed_clear\":1,\"filament_loaded\":true}"] {
        dec::<StartPrint>(&mut d, "StartPrint", i);
    }
    for i in ["{\"mode\":\"ask\"}", "{\"mode\":\"design\",\"extra\":[\"camera\",\"slice\",\"camera\",\"start_print\"]}", "{\"mode\":\"Plan\"}",
        "{\"mode\":\"ask\",\"extra\":[\"fly\"]}", "{\"mode\":\"ask\",\"extra\":null}", "{\"extra\":[]}"] {
        dec::<AutoPermissions>(&mut d, "AutoPermissions", i);
    }
    jsonl(&dir, "decode_types.jsonl", &d);

    // ---- decoding stored rows ----
    let mut r = Vec::new();
    for (_, e) in events() {
        let data = e.to_json().to_string();
        row(&mut r, &e.type_name(), 1, &data);
    }
    let req_old = |state: &str| {
        let mut q: Value = serde_json::to_value(request(true, PrintRequestState::Queued)).unwrap();
        q["state"] = state.into();
        for k in ["file_name", "time_lapse"] {
            q.as_object_mut().unwrap().shift_remove(k);
        }
        for k in ["settings", "size_mm"] {
            q["summary"].as_object_mut().unwrap().shift_remove(k);
        }
        json!({"type": "print_request_filed", "request": q}).to_string()
    };
    for st in ["awaiting_review", "approved", "queued", "declined", "expired", "paused"] {
        row(&mut r, "print_request_filed", 1, &req_old(st));
        row(&mut r, "print_request_moved", 1, &format!(r#"{{"type":"print_request_moved","request_id":"preq_1","to":"{st}","reason":null,"by":{{"kind":"person"}}}}"#));
    }
    let st = serde_json::to_value(status(false)).unwrap();
    row(&mut r, "device_state_changed", 1, &json!({"type": "device_state_changed", "status": st}).to_string());
    for data in [
        r#"{"type":"print_queue_reordered","order":["preq_a","preq_b"]}"#,
        r#"{"type":"print_queue_reordered","order":[],"previous":null}"#,
        r#"{"type":"print_request_moved","request_id":"preq_1","to":"done","by":{"kind":"system"}}"#,
        r#"{"type":"spool_loaded","spool_id":"spool_1"}"#,
        r#"{"type":"filament_used","spool_id":"spool_1","grams":5}"#,
        r#"{"type":"filament_used","spool_id":"spool_1","grams":"5"}"#,
        r#"{"type":"filament_used","spool_id":"spool_1","grams":null}"#,
        r#"{"type":"filament_used","spool_id":"spool_1","grams":0.4000000059604645,"request_id":null}"#,
        r#"{"spool_id":"spool_1","type":"spool_removed"}"#,
        r#"{"type":"spool_removed","spool_id":"spool_1","added_later":{"b":1,"a":2}}"#,
        r#"{"type":"spool_removed","spool_id":"a","spool_id":"b"}"#,
        r#"{"type":"spool_removed"}"#,
        r#"{"type":"from_the_future","x":[1,2,{"y":null}],"z":"ü","n":1.50,"big":18446744073709551616}"#,
        r#"{"type":"unknown","type_name":"x","v":1,"data":{}}"#,
        r#"{"x":1}"#,
        r#"{}"#,
        r#"[]"#,
        r#"null"#,
        r#""spool_removed""#,
        r#"5"#,
        r#"{"type":5}"#,
    ] {
        row(&mut r, "from_row", 1, data);
    }
    // The type column and the version do not steer decoding: only the body's `type` does.
    row(&mut r, "server_started", 1, r#"{"type":"spool_removed","spool_id":"s"}"#);
    row(&mut r, "spool_removed", 99, r#"{"type":"spool_removed","spool_id":"s"}"#);
    row(&mut r, "spool_removed", 2, r#"{"type":"spool_removed_v2","spool":"s"}"#);
    row(&mut r, "other_column", 7, r#"{"type":"not_it","k":1}"#);
    jsonl(&dir, "decode_events.jsonl", &r);

    // ---- stream keys and ids ----
    let keys = ["server", "preq:preq_1", "dev:dev_1", "spool:spool_1", "preq:", "dev:", "spool:", "dev:a:b", "dev::", "dev:ü 🖨",
        "dev:spool_1", "", ":", ":x", "server:", "server:x", "Server", "SERVER", " server", "server ", "dev", "device:dev_1",
        "print_request:preq_1", "gizmo:1", "Dev:1", "dev :1", "nonsense"];
    let k: Vec<Value> = keys.iter().map(|k| match StreamId::from_key(k) {
        Some(st) => json!({"key": k, "ok": true, "stream": s(&st), "rekey": st.key()}),
        None => json!({"key": k, "ok": false}),
    }).collect();
    jsonl(&dir, "stream_keys.jsonl", &k);
    pretty(&dir, "ids.json", &json!({
        "prefixes": {"DeviceId": DeviceId::PREFIX, "PrintRequestId": PrintRequestId::PREFIX, "SpoolId": SpoolId::PREFIX},
        "new_id_shape": "<prefix>_<32 lowercase hex: a UUIDv7 without hyphens>",
        "new_id_regex": "^(dev|preq|spool)_[0-9a-f]{12}7[0-9a-f]{3}[89ab][0-9a-f]{15}$",
        "parsing": "none: any JSON string is accepted as any id (see decode_types.jsonl, DeviceId)",
    }));

    // ---- permissions ----
    let mut cases = Vec::new();
    let mut extras: Vec<BTreeSet<Capability>> = vec![BTreeSet::new()];
    extras.extend(CAPS.iter().map(|c| BTreeSet::from([*c])));
    extras.push([Capability::Camera, Capability::StartPrint].into());
    extras.push(CAPS.into_iter().collect());
    for mode in [PermissionMode::Ask, PermissionMode::Design, PermissionMode::Plan] {
        for extra in &extras {
            let p = AutoPermissions { mode, extra: extra.clone() };
            let decisions: serde_json::Map<String, Value> = CAPS.iter()
                .map(|c| (s(c).trim_matches('"').to_string(), serde_json::to_value(p.decide(*c)).unwrap())).collect();
            cases.push(json!({"permissions": s(&p), "granted": s(&p.granted()), "decisions": decisions}));
        }
    }
    cases.push(json!({"default": s(&AutoPermissions::default())}));
    jsonl(&dir, "permissions.jsonl", &cases);

    // ---- rules ----
    let mut t = Vec::new();
    for a in STATES {
        t.push(json!({"state": a, "terminal": a.is_terminal(),
            "can_become": STATES.iter().filter(|b| a.can_become(**b)).collect::<Vec<_>>()}));
    }
    jsonl(&dir, "transitions.jsonl", &t);

    let names = ["a8-front", "phone-stand", "hook", "a8-fit-test", "gear-20t", "", "A8-front", "a8 front", "a8_front", "a8--front", "-a8", "a8-",
        "-", "a8-front.gcode", "../a8", "h\u{e4}ken", "part", "v", "v2", "vv2", "version", "version2", "v1a", "123", "1-2", "final-v2", "test-print-3",
        "a-hook", "the-hook", "a8-race-front-module-only-ballast-pockets", "abcdefghijklmnopqrstuvwxyz012345", "abcdefghijklmnopqrstuvwxyz0123456",
        "ääääääääääääääää", "äääääääääääääääää", "hook\n", "untitled", "reprint-copy", "gcode-stl", "x"];
    let n: Vec<Value> = names.iter().map(|n| match check_file_name(n) {
        Ok(()) => json!({"name": n, "ok": true}),
        Err(e) => json!({"name": n, "ok": false, "error": e}),
    }).collect();
    jsonl(&dir, "file_names.jsonl", &n);

    let mut p = Vec::new();
    let titles = ["Phone stand", "  Phone -- stand!! ", "", "???", "Häken für Müller", "A very long title that goes on and on and on forever",
        "abcdefghijklmnopqrstuvwxyz0123456789abc defg", "UPPER 123", "x", "🖨🖨", "tab\tand\nnewline"];
    for title in titles {
        for id in [preq().0.as_str(), "abc", "", "preq_üüüüüüü"] {
            for file_name in [None, Some("given")] {
                let mut q = request(false, PrintRequestState::Queued);
                q.title = title.into();
                q.id = id.into();
                q.file_name = file_name.map(String::from);
                p.push(json!({"title": title, "id": id, "file_name": file_name, "printer_file": q.printer_file()}));
            }
        }
    }
    jsonl(&dir, "printer_file.jsonl", &p);

    let bits = |x: f32| format!("{:08x}", x.to_bits());
    let mut f = Vec::new();
    for state in PSTATES {
        let mut st = status(false);
        st.state = state;
        f.push(json!({"fn": "accepts_job", "state": state, "result": st.accepts_job()}));
    }
    let off = DeviceStatus { ts: Ts(T0), ..DeviceStatus::offline(dev()) };
    f.push(json!({"fn": "offline", "note": "ts is the current time; fixed here", "result": s(&off)}));
    for rem in [0.0f32, 9.9, 10.0, 20.0, 100.0, f32::NAN] {
        for g in [-10.0f32, 0.0, 10.0, 90.0, 90.00001, f32::NAN] {
            let mut sp = spool(false);
            sp.remaining_g = rem;
            f.push(json!({"fn": "has_enough_for", "remaining_bits": bits(rem), "grams_bits": bits(g), "result": sp.has_enough_for(g)}));
        }
    }
    let ls = [None, Some(0u32), Some(1), Some(7), Some(100), Some(u32::MAX)];
    let ps = [None, Some(0.0f32), Some(0.5), Some(1.5), Some(-1.0)];
    for l in ls {
        for t in ls {
            for pr in ps {
                let a = PrintReach { layer: l, total_layers: t, progress: pr };
                f.push(json!({"fn": "share", "reach": s(&a), "result_bits": a.share().map(bits)}));
            }
        }
    }
    let rs: Vec<PrintReach> = [(None, None, None), (Some(1), Some(10), Some(0.1)), (Some(5), None, Some(0.9)), (None, Some(20), None), (Some(3), Some(30), Some(0.5))]
        .into_iter().map(|(layer, total_layers, progress)| PrintReach { layer, total_layers, progress }).collect();
    for a in &rs {
        for b in &rs {
            f.push(json!({"fn": "further", "self": s(a), "other": s(b), "result": s(&a.further(*b))}));
        }
    }
    jsonl(&dir, "functions.jsonl", &f);

    numbers(&dir);
    strings(&dir);
    parse_errors(&dir);
}
