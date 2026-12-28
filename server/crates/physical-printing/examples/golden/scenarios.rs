//! The scenarios. Each is a list of steps; `main.rs` explains the ops by running them.

use crate::base_config;
use serde_json::{Value, json};

const H: i64 = 3_600_000;
const LAYERED: &str = "G28\nM83\n\
    ;LAYER_CHANGE\nG1 Z0.2\nG1 X10 E10\n;LAYER_CHANGE\nG1 Z0.4\nG1 X20 E20\n\
    ;LAYER_CHANGE\nG1 Z0.6\nG1 X30 E30\n;LAYER_CHANGE\nG1 Z0.8\nG1 X40 E40\n";

fn merge(mut a: Value, b: Value) -> Value {
    for (k, v) in b.as_object().unwrap() {
        a[k] = v.clone();
    }
    a
}

fn profile() -> Value {
    json!({"bed_mm": [256.0, 256.0, 256.0], "nozzle_mm": 0.4, "preset_family": "elegoo-cc2",
           "materials": ["PLA", "PETG"], "time_lapse": true})
}

/// A list of steps being put together.
#[derive(Default)]
struct S(Vec<Value>);

impl S {
    fn op(&mut self, op: &str, args: Value) -> &mut Self {
        self.0.push(merge(json!({"op": op}), args));
        self
    }
    fn blob(&mut self, save: &str, text: &str) -> &mut Self {
        self.op("put_blob", json!({"save": save, "text": text, "name": format!("{save}.gcode")}))
    }
    /// Store a G-code file of its own and file a request for it, saved as `name`.
    fn file_with(&mut self, name: &str, more: Value) -> &mut Self {
        let gcode = format!("g_{name}");
        self.blob(&gcode, &format!("G28\nG1 X10 Y10 E1 ; file {name}\n"));
        self.refile(name, merge(json!({"gcode": format!("${gcode}")}), more))
    }
    fn refile(&mut self, name: &str, more: Value) -> &mut Self {
        let base = json!({"save": name, "printer": 0, "title": "Bracket", "file_name": "bracket",
            "note": "holds the thing", "material": "PLA", "preset_family": "elegoo-cc2",
            "settings": {"quality": "standard"}});
        self.op("file", merge(base, more))
    }
    fn file(&mut self, name: &str) -> &mut Self {
        self.file_with(name, json!({}))
    }
    fn spool(&mut self, name: &str, material: &str, grams: f64) -> &mut Self {
        self.op("add_spool", json!({"save": name, "material": material, "initial_g": grams}))
    }
    fn load(&mut self, name: &str, printer: Value) -> &mut Self {
        self.op("load_spool", json!({"spool": format!("${name}"), "printer": printer}))
    }
    fn start(&mut self) -> &mut Self {
        self.op("start_next", json!({"printer": 0}))
    }
    fn start_id(&mut self, name: &str) -> &mut Self {
        self.op("start_request", json!({"id": format!("${name}")}))
    }
    fn id(&mut self, op: &str, name: &str, more: Value) -> &mut Self {
        self.op(op, merge(json!({"id": format!("${name}")}), more))
    }
    fn report(&mut self, state: &str, more: Value) -> &mut Self {
        self.op("report", merge(json!({"printer": 0, "state": state}), more))
    }
    fn set(&mut self, state: &str, more: Value) -> &mut Self {
        self.op("set_printer", merge(json!({"printer": 0, "state": state}), more))
    }
    fn fake(&mut self, how: Value) -> &mut Self {
        self.op("fake", merge(json!({"printer": 0}), how))
    }
    fn schedule(&mut self, name: &str, at_ms: i64) -> &mut Self {
        self.id("schedule_start", name, json!({"at_ms": at_ms}))
    }
    fn due(&mut self, now_ms: i64) -> &mut Self {
        self.op("start_due", json!({"now_ms": now_ms}))
    }
    fn spawn(&mut self, label: &str, call: Value) -> &mut Self {
        self.op("spawn", json!({"as": label, "call": call}))
    }
    fn wait_upload(&mut self, count: u32) -> &mut Self {
        self.op("wait_upload", json!({"printer": 0, "count": count}))
    }
    fn release_upload(&mut self) -> &mut Self {
        self.op("release_upload", json!({"printer": 0}))
    }
    fn join(&mut self, label: &str) -> &mut Self {
        self.op("join", json!({"task": label}))
    }
    fn restart(&mut self) -> &mut Self {
        self.op("restart", json!({}))
    }
}

struct All(Vec<Value>);

impl All {
    fn add(&mut self, name: &str, about: &str, f: impl FnOnce(&mut S)) {
        self.with(name, about, json!({}), 1, f);
    }
    fn with(&mut self, name: &str, about: &str, config: Value, printers: usize, f: impl FnOnce(&mut S)) {
        let mut s = S::default();
        f(&mut s);
        let number = self.0.len() + 1;
        self.0.push(json!({
            "name": format!("{number:02}_{name}"),
            "about": about,
            "config": merge(base_config(), config),
            "printers": vec![profile(); printers],
            "steps": s.0,
        }));
    }
}

fn start_next_call() -> Value {
    json!({"op": "start_next", "printer": 0})
}
fn start_call(name: &str) -> Value {
    json!({"op": "start_request", "id": format!("${name}")})
}

/// A 1000 g spool in the printer and a running print of the four-layer file.
fn layered_run(s: &mut S) {
    s.spool("s", "PLA", 1000.0).load("s", json!(0));
    start_layered(s, "r");
}
fn start_layered(s: &mut S, name: &str) {
    s.blob("layered", LAYERED);
    s.refile(name, json!({"gcode": "$layered"})).start_id(name);
}
fn layer(s: &mut S, state: &str, layer: u32, more: Value) {
    s.report(state, merge(json!({"progress": 0.9, "layer": layer, "total_layers": 4}), more));
}

fn filed_row(id: &str, state: &str) -> Value {
    json!({"type": "print_request_filed", "request": {
        "id": id, "device_id": "$printer0", "title": format!("Seeded {id}"), "note": "", "model": null,
        "gcode": "$g", "summary": {"weight_g": 20.0, "time_s": 60, "layers": 4, "material": "PLA",
            "nozzle_c": 220.0, "bed_c": 60.0, "preset_family": "elegoo-cc2"},
        "spool_id": null, "state": state, "created": 0, "updated": 0, "reason": null}})
}
fn moved_row(id: &str, to: &str) -> Value {
    json!({"type": "print_request_moved", "request_id": id, "to": to, "reason": null, "by": {"kind": "person"}})
}
fn seed(s: &mut S, id: &str, states: &[&str]) {
    let mut events = vec![filed_row(id, "drafted")];
    events.extend(states.iter().map(|t| moved_row(id, t)));
    s.op("append_log", json!({"stream": {"kind": "print_request", "id": id}, "events": events}));
}

pub fn all() -> Vec<Value> {
    let mut a = All(Vec::new());
    filing(&mut a);
    queue(&mut a);
    starting(&mut a);
    watching(&mut a);
    filament(&mut a);
    scheduling(&mut a);
    a.0
}

fn filing(a: &mut All) {
    a.add("happy_path", "file, start, print, finish; the spool is charged", |s| {
        s.spool("s", "PLA", 1000.0).load("s", json!(0));
        s.file("r").op("queue", json!({}));
        s.op("start_next", json!({"printer": 0, "level_bed": true}));
        s.report("printing", json!({"progress": 0.5})).report("finished", json!({"progress": 1.0}));
        s.op("list_requests", json!({}));
        s.op("request_of_file", json!({"printer": 0, "file": "bracket.gcode"}));
        s.op("request_of_file", json!({"printer": 0, "file": "other.gcode"}));
    });
    a.add("filed_fields", "model, media type, empty preset family, settings, size from bounds", |s| {
        s.op("put_blob", json!({"save": "model", "text": "solid x", "name": "x.stl", "media_type": "model/stl"}));
        s.file_with("a", json!({"model": "$model", "preset_family": "", "time_lapse": true,
            "settings": {"b": "2", "a": "1"}, "material": "petg", "title": "  Spaced  "}));
        s.op("put_blob", json!({"save": "g_typed", "text": "G28\n", "media_type": "text/plain"}));
        s.refile("b", json!({"gcode": "$g_typed", "settings": {}}));
        s.op("analyzer", json!({"report": {"bounds_mm": [1.0, 1.0, 0.0, 0.0, 2.0, 2.0]}}));
        s.file("negative_size");
        s.op("analyzer", json!({"report": {"bounds_mm": [0.0, 0.0, 0.0, "inf", 2.0, 2.0]}}));
        s.file("infinite_size");
        s.op("analyzer", json!({"report": {"bounds_mm": [1.0, 1.0, 1.0, 1.0, 1.0, 1.0]}}));
        s.file("zero_size");
    });
    a.add("filing_refusals", "every refusal of file_request, and nothing is logged", |s| {
        s.blob("g", "G28\n");
        let g = json!({"gcode": "$g"});
        let with = |more: Value| merge(g.clone(), more);
        s.refile("x", with(json!({"title": "  "})));
        s.refile("x", with(json!({"printer": "dev_missing"})));
        s.refile("x", with(json!({"material": "TPU"})));
        s.refile("x", with(json!({"preset_family": "bambu-x1"})));
        s.refile("x", with(json!({"model": {"sha256": "ab".repeat(32), "size": 1, "name": null, "media_type": null}})));
        s.refile("x", json!({"gcode": {"sha256": "00".repeat(32), "size": 1, "name": null, "media_type": null}}));
        s.op("put_blob", json!({"save": "binary", "hex": "fffefd00"}));
        s.refile("x", json!({"gcode": "$binary"}));
        for bad in [json!({"layers": 0}), json!({"filament_g": 0.0}), json!({"filament_g": -1.0}),
                    json!({"filament_g": "nan"}), json!({"filament_g": "inf"})] {
            s.op("analyzer", json!({"report": bad}));
            s.refile("x", g.clone());
        }
        s.op("analyzer", json!({"report": {}}));
        s.refile("x", with(json!({"spool": "spool_missing"})));
        s.blob("damaged", "G28 ; to be damaged\n");
        s.op("tamper_blob", json!({"blob": "$damaged", "text": "something else"}));
        s.refile("x", json!({"gcode": "$damaged"}));
    });
    a.add("filing_no_time_lapse_printer", "a time lapse from a printer that has none; a profile with no materials takes anything", |s| {
        s.blob("g", "G28\n");
        s.refile("x", json!({"gcode": "$g", "time_lapse": true, "printer": 0}));
    });
    let last = a.0.last_mut().unwrap();
    last["printers"][0]["time_lapse"] = json!(false);
    last["printers"][0]["materials"] = json!([]);
    last["steps"].as_array_mut().unwrap().push(json!({"op": "file", "save": "y", "printer": 0, "title": "T",
        "file_name": "t", "note": "", "material": "Unobtainium", "preset_family": "elegoo-cc2", "settings": {},
        "gcode": "$g"}));
    a.add("failing_report", "failed checks are listed, joined with '; '", |s| {
        s.op("analyzer", json!({"report": {"checks": [
            {"name": "homes_first", "ok": true, "detail": "G28 before the first move"},
            {"name": "fits_bed", "ok": false, "detail": "x reaches 300 mm"}]}}));
        s.file("a");
        s.op("analyzer", json!({"report": {"layers": 0, "checks": [
            {"name": "fits_bed", "ok": false, "detail": "x reaches 300 mm"},
            {"name": "temps", "ok": false, "detail": "nozzle 400 C"}]}}));
        s.file("b");
    });
    a.add("filing_spool_checks", "a named spool must exist, match and hold the print plus 10 g", |s| {
        s.spool("petg", "PETG", 1000.0).spool("small", "PLA", 52.4).spool("exact", "PLA", 52.5).spool("low", "pla", 1000.0);
        s.file_with("a", json!({"spool": "$petg"}));
        s.file_with("b", json!({"spool": "$small"}));
        s.file_with("c", json!({"spool": "$exact"}));
        s.file_with("d", json!({"spool": "$low"}));
    });
    a.add("file_names", "a name is numbered when taken by any request for the printer, also ended ones", |s| {
        s.file("a").file("b").id("cancel", "a", json!({})).restart().file("c");
        s.file_with("d", json!({"file_name": "bracket-2"}));
        s.file_with("e", json!({"file_name": "hook"}));
    });
    a.add("log_cannot_be_written", "a store error comes back as Other and nothing changes", |s| {
        s.file("a").op("fail_log", json!({}));
        s.file("b").spool("s", "PLA", 100.0).start();
        s.id("cancel", "a", json!({})).op("fail_log", json!({"on": false})).start();
    });
}

fn queue(a: &mut All) {
    a.add("filing_only_queues", "nothing starts by itself; an agent can only take out what waits", |s| {
        s.file("a").file("b").due(H);
        s.op("start_next", json!({"printer": 0, "bed_clear": false}));
        s.op("start_request", json!({"id": "$a", "filament_loaded": false}));
        s.start();
        s.id("withdraw", "a", json!({}));
        s.id("cancel", "a", json!({"by": "agent"}));
        s.id("cancel", "a", json!({"by": "system"}));
        s.id("withdraw", "b", json!({}));
    });
    a.add("log_with_approval_step", "old states awaiting_review, approved and declined read from the log", |s| {
        s.file("filed").file("approved").file("declined");
        for (name, to) in [("filed", "awaiting_review"), ("approved", "awaiting_review"),
                           ("approved", "approved"), ("declined", "declined")] {
            let id = format!("${name}");
            s.op("append_log", json!({"stream": {"kind": "print_request", "id": id},
                "events": [moved_row(&id, to)]}));
        }
        s.restart();
    });
    a.add("remove_from_queue", "takes out only what waits, and its scheduled start", |s| {
        s.file("a").file("b").schedule("b", H);
        s.id("remove_from_queue", "b", json!({"by": "agent"}));
        s.start_id("a");
        for name in ["a", "b"] {
            for by in ["agent", "person"] {
                s.id("remove_from_queue", name, json!({"by": by}));
            }
        }
        s.op("remove_from_queue", json!({"id": "preq_missing"}));
        s.op("get", json!({"id": "preq_missing"}));
    });
    a.add("reorder", "only a permutation of the queue; no row when unchanged; survives a restart", |s| {
        s.file("a").file("b").file("c").file("gone").id("cancel", "gone", json!({}));
        for order in [json!(["$a", "$b"]), json!(["$a", "$b", "$c", "$gone"]), json!(["$a", "$a", "$c"]),
                      json!(["$a", "$b", "preq_missing"]), json!(["$a", "$b", "$c"]), json!(["$c", "$a", "$b"])] {
            s.op("reorder", json!({"order": order}));
        }
        s.start().restart();
    });
    a.add("reorder_rows_in_log", "replay of reorder rows with unknown, repeated and missing ids", |s| {
        s.file("a").file("b").file("c");
        s.op("append_log", json!({"stream": {"kind": "server"}, "events": [
            {"type": "print_queue_reordered", "order": ["$c", "preq_missing", "$c", "$a"]}]}));
        s.restart();
    });
    a.with("availability", "next, current, queued and availability per printer", json!({}), 2, |s| {
        s.file("a").file("b");
        s.op("availability", json!({"printer": 0}));
        s.op("availability", json!({"printer": 1}));
        s.op("availability", json!({"printer": "dev_missing"}));
        s.fake(json!({"status": "unreachable"}));
        s.op("availability", json!({"printer": 0}));
        s.fake(json!({"status": "refused"}));
        s.op("availability", json!({"printer": 0}));
        s.fake(json!({"status": "ok"})).set("finished", json!({}));
        s.op("availability", json!({"printer": 0}));
    });
}

fn starting(a: &mut All) {
    a.add("start_confirmations", "both confirmations are needed", |s| {
        s.file("a");
        for (bed, loaded) in [(false, true), (true, false), (false, false)] {
            s.op("start_next", json!({"printer": 0, "bed_clear": bed, "filament_loaded": loaded}));
            s.op("start_request", json!({"id": "$a", "bed_clear": bed, "filament_loaded": loaded}));
        }
        // The confirmation is checked first.
        s.op("start_next", json!({"printer": "dev_missing", "bed_clear": false}));
    });
    a.add("start_refused_states", "unknown, busy or silent printer; nothing to start; not queued", |s| {
        s.start();
        s.file("a");
        s.op("start_next", json!({"printer": "dev_missing"}));
        s.op("start_request", json!({"id": "preq_missing"}));
        for state in ["printing", "offline", "error", "busy", "preparing", "paused"] {
            s.set(state, json!({})).start();
            s.set("idle", json!({}));
        }
        for how in ["unreachable", "refused", "unsupported", "other"] {
            s.fake(json!({"status": how})).start();
        }
        s.fake(json!({"status": "ok"})).id("cancel", "a", json!({})).start_id("a").start();
    });
    a.add("start_from_finished", "a finished printer takes a job; level_bed and time_lapse reach the printer", |s| {
        s.file_with("a", json!({"time_lapse": true})).set("finished", json!({"progress": 1.0}));
        s.op("start_next", json!({"printer": 0, "level_bed": true}));
    });
    a.with("one_job_per_printer", "one job at a time; a request goes to its own printer", json!({}), 2, |s| {
        s.file("a").start().file("b").start().start_id("b");
        s.op("start_next", json!({"printer": 1}));
        s.file_with("c", json!({"printer": 1}));
        s.op("start_next", json!({"printer": 1}));
    });
    a.add("stored_gcode_changed", "what prints is what was filed: hash, presence and size", |s| {
        s.file("a");
        s.op("tamper_blob", json!({"blob": "$a_gcode", "text": "G1 X999 ; not what was reviewed\n"}));
        s.start();
        s.op("tamper_blob", json!({"blob": "$a_gcode"}));
        s.start();
        s.id("cancel", "a", json!({}));
        s.blob("g", "G28\n");
        let mut row = filed_row("preq_size", "drafted");
        row["request"]["gcode"] = json!({"sha256": "$sha", "size": 999, "name": null, "media_type": null});
        s.op("put_blob", json!({"save": "wrong", "text": "G28\n"}));
        // The hash of "G28\n".
        row["request"]["gcode"]["sha256"] = json!(sha_of_g28());
        s.op("append_log", json!({"stream": {"kind": "print_request", "id": "preq_size"},
            "events": [row, moved_row("preq_size", "queued")]}));
        s.restart().start();
    });
    a.add("upload_failures", "a failed send goes back to the front of the queue with the reason", |s| {
        s.file("a").file("b");
        for how in ["unreachable", "refused", "unsupported", "other"] {
            s.fake(json!({"upload": how})).start();
        }
        s.fake(json!({"upload": "ok"}));
        s.op("start_request", json!({"id": "$a", "bed_clear": false}));
        s.start_id("a");
    });
    a.add("upload_failure_moves_to_front", "a request further back that fails to send becomes next", |s| {
        s.file("a").file("b").file("c").fake(json!({"upload": "unreachable"})).start_id("c");
    });
    a.add("start_refused_by_printer", "a refusal waits again", |s| {
        s.file("a").fake(json!({"start": "refused"})).start().fake(json!({"start": "ok"})).start();
    });
    for how in ["unreachable", "unsupported", "other"] {
        a.add(&format!("start_unanswered_{how}"), "no clear answer: the request fails, it is not offered again", |s| {
            s.file("a").fake(json!({"start": how})).start().fake(json!({"start": "ok"})).start().start_id("a");
        });
    }
    a.add("send_outlived_by_second_confirmation", "a send does not use a later confirmation", |s| {
        s.file("a").fake(json!({"upload": "hold"}));
        s.spawn("first", start_call("a")).wait_upload(1);
        s.report("printing", json!({"progress": 0.1}));
        s.report("finished", json!({"progress": 1.0}));
        s.spawn("second", start_call("a"));
        s.id("wait_state", "a", json!({"state": "armed"}));
        s.fake(json!({"upload": "ok"})).release_upload();
        s.join("first").join("second");
    });
    a.add("second_start_while_sending", "a second start during the send is refused", |s| {
        s.file("a").file("b").fake(json!({"upload": "hold"}));
        s.spawn("first", start_next_call()).wait_upload(1);
        s.start().start_id("a").start_id("b");
        s.schedule("b", H);
        s.fake(json!({"upload": "ok"})).release_upload().join("first");
    });
    a.add("caller_goes_away", "the start finishes although its caller is gone", |s| {
        s.file("a").fake(json!({"upload": "hold"}));
        s.spawn("caller", start_call("a")).wait_upload(1);
        s.op("abort", json!({"task": "caller"}));
        s.release_upload();
        s.id("wait_state", "a", json!({"state": "running"}));
    });
    a.with("send_timeout", "a send that never ends is given up and frees the printer",
        json!({"send_timeout_ms": 50}), 1, |s| {
        s.file("stuck").file("next").fake(json!({"upload": "hold"})).start_id("stuck");
        s.fake(json!({"upload": "ok"})).start_id("next");
    });
    a.add("cancel_during_upload", "cancelled while sending: nothing starts", |s| {
        s.file("a").fake(json!({"upload": "hold"}));
        s.spawn("t", start_next_call()).wait_upload(1);
        s.id("cancel", "a", json!({}));
        s.release_upload().join("t");
    });
    a.add("cancel_during_failing_upload", "cancelled while sending, then the send fails: stays cancelled", |s| {
        s.file("a").fake(json!({"upload": "hold"}));
        s.spawn("t", start_next_call()).wait_upload(1);
        s.id("cancel", "a", json!({}));
        s.fake(json!({"upload": "unreachable"})).release_upload().join("t");
    });
    for seen in [false, true] {
        let name = if seen { "printer_taken_and_seen_during_upload" } else { "printer_taken_during_upload" };
        a.add(name, "another job used the printer during the send", |s| {
            s.file("a").fake(json!({"upload": "hold"}));
            s.spawn("t", start_next_call()).wait_upload(1);
            if seen {
                s.report("printing", json!({"progress": 0.1})).set("finished", json!({"progress": 1.0}));
            } else {
                s.set("printing", json!({"progress": 0.1}));
            }
            s.fake(json!({"upload": "ok"})).release_upload().join("t");
        });
    }
    for (name, state) in [("offline", "offline"), ("error", "error"), ("busy", "busy")] {
        a.add(&format!("printer_{name}_after_upload"), "not ready after the send: back to the queue", |s| {
            s.file("a").fake(json!({"upload": "hold"}));
            s.spawn("t", start_next_call()).wait_upload(1);
            s.set(state, json!({}));
            s.fake(json!({"upload": "ok"})).release_upload().join("t");
        });
    }
    a.add("printer_silent_after_upload", "no status after the send: back to the queue", |s| {
        s.file("a").fake(json!({"upload": "hold"}));
        s.spawn("t", start_next_call()).wait_upload(1);
        s.fake(json!({"status": "unreachable", "upload": "ok"})).release_upload().join("t");
    });
    let during_read = |a: &mut All, name: &str, prep: fn(&mut S), change: fn(&mut S)| {
        a.add(name, "something changes while the G-code is read before arming", |s| {
            s.file("a").file("b");
            prep(s);
            s.op("hold_blob_read", json!({}));
            s.spawn("t", start_next_call()).op("wait_blob_read", json!({"count": 1}));
            change(s);
            s.op("release_blob_read", json!({})).join("t");
        });
    };
    during_read(a, "queue_reordered_while_preparing", |_| {}, |s| {
        s.op("reorder", json!({"order": ["$b", "$a"]}));
    });
    during_read(a, "printer_used_while_preparing", |_| {}, |s| {
        s.report("printing", json!({"progress": 0.1})).report("finished", json!({"progress": 1.0}));
    });
    during_read(a, "request_cancelled_while_preparing", |_| {}, |s| {
        s.id("cancel", "a", json!({})).id("cancel", "b", json!({}));
    });
    during_read(a, "spool_changed_while_preparing", |s| { s.spool("s", "PETG", 500.0); }, |s| {
        s.load("s", json!(0));
    });
    a.add("cancel_running", "cancelling a running print stops the printer; who may", |s| {
        s.file("a").start();
        s.id("cancel", "a", json!({"by": "agent"}));
        s.id("cancel", "a", json!({}));
        s.id("cancel", "a", json!({}));
        s.op("cancel", json!({"id": "preq_missing"}));
    });
    a.add("cancel_stop_not_confirmed", "the printer does not confirm the stop", |s| {
        s.spool("s", "PLA", 500.0).load("s", json!(0)).file("a").start();
        s.set("printing", json!({"progress": 0.25})).fake(json!({"stop": "unreachable"}));
        s.id("cancel", "a", json!({}));
    });
    a.add("cancel_printer_gone", "the printer is no longer registered", |s| {
        s.file("a").start().op("unregister_printer", json!({"printer": 0}));
        s.id("cancel", "a", json!({}));
        s.start().op("availability", json!({"printer": 0}));
    });
    a.add("cancel_silent_printer", "no status before the stop: the last seen progress is charged", |s| {
        s.spool("s", "PLA", 500.0).load("s", json!(0)).file("a").start();
        s.report("printing", json!({"progress": 0.5})).fake(json!({"status": "unreachable"}));
        s.id("cancel", "a", json!({}));
    });
    a.add("time_lapse_only_when_asked", "filing starts and records nothing", |s| {
        s.file_with("a", json!({"time_lapse": false})).start().report("finished", json!({}));
        s.file_with("b", json!({"time_lapse": true})).start();
    });
}

fn sha_of_g28() -> String {
    use sha2::{Digest, Sha256};
    hex::encode(Sha256::digest(b"G28\n"))
}

fn watching(a: &mut All) {
    a.add("state_changes_logged", "changes of state are logged, progress ticks are not", |s| {
        for (state, progress) in [("idle", None), ("idle", None), ("printing", Some(0.1)), ("printing", Some(0.2)),
                                  ("printing", Some(0.3)), ("paused", Some(0.3))] {
            s.report(state, json!({"progress": progress}));
        }
        s.restart().report("paused", json!({})).report("busy", json!({}));
    });
    a.add("printer_error", "an error fails the running request with the printer's message", |s| {
        s.file("a").start().report("error", json!({"message": "nozzle clog"}));
        s.set("idle", json!({})).file("b").start().report("error", json!({}));
    });
    a.add("offline_grace", "offline is no failure; flagged after the grace period", |s| {
        s.file("a").start();
        s.report("printing", json!({"progress": 0.4, "now_ms": 0}));
        s.report("offline", json!({"now_ms": 0}));
        s.op("availability", json!({"printer": 0, "now_ms": 119_999}));
        s.op("availability", json!({"printer": 0, "now_ms": 120_000}));
        s.op("check_offline", json!({"now_ms": 120_000}));
        s.report("offline", json!({"now_ms": 60_000}));
        s.op("availability", json!({"printer": 0, "now_ms": 600_000}));
        s.report("printing", json!({"progress": 0.7, "now_ms": 120_001}));
        s.op("availability", json!({"printer": 0, "now_ms": 1_200_000}));
        s.report("finished", json!({"progress": 1.0}));
    });
    for (name, progress) in [("done_at_99", Some(0.99)), ("done_at_98", Some(0.98)), ("failed_at_97", Some(0.979)),
                             ("failed_at_50", Some(0.5)), ("failed_unknown", None)] {
        a.add(&format!("idle_{name}"), "idle without finished counts only near 100%", |s| {
            s.spool("s", "PLA", 500.0).load("s", json!(0)).file("a").start();
            s.report("printing", json!({"progress": progress})).report("idle", json!({}));
        });
    }
    let grace = json!({"start_grace_ms": 90_000});
    a.with("start_grace_idle", "a stale idle is ignored within the grace period", grace.clone(), 1, |s| {
        s.file("a").start();
        s.report("idle", json!({"now_ms": 0})).report("finished", json!({"now_ms": 89_999}));
        s.report("idle", json!({"now_ms": 90_000}));
    });
    a.with("start_grace_error", "an error is believed at once", grace.clone(), 1, |s| {
        s.file("a").start().report("error", json!({"now_ms": 0}));
    });
    for state in ["busy", "preparing", "printing", "paused"] {
        a.with(&format!("start_grace_seen_{state}"), "once seen working, finished is believed", grace.clone(), 1, |s| {
            s.file("a").start();
            s.report(state, json!({"now_ms": 0})).report("finished", json!({"now_ms": 1}));
        });
    }
    a.with("ignored_finish_lends_nothing", "an ignored finish does not lend its progress", grace.clone(), 1, |s| {
        s.file("a").start();
        s.report("finished", json!({"progress": 1.0, "now_ms": 0}));
        s.report("printing", json!({"now_ms": 0}));
        s.report("idle", json!({"now_ms": 0}));
    });
    a.with("stopped_before_grace", "a stop reported within the grace period is ignored", grace, 1, |s| {
        s.file("a").start();
        s.report("finished", json!({"job_cancelled": true, "now_ms": 0}));
        s.report("finished", json!({"job_cancelled": true, "now_ms": 90_000}));
    });
    a.add("start_on_printer_screen", "a queued file started on the printer runs as that request", |s| {
        s.file("a").file("b");
        s.report("printing", json!({"progress": 0.1, "job_file": "bracket-2.gcode"}));
        s.report("finished", json!({"progress": 1.0, "job_file": "bracket-2.gcode"}));
    });
    for state in ["preparing", "printing", "paused"] {
        a.add(&format!("start_on_screen_{state}"), "with a path before the file name", |s| {
            s.file("a").schedule("a", H);
            s.report(state, json!({"job_file": "/local/usb/bracket.gcode"}));
        });
    }
    a.add("unknown_job_uses_the_bed", "a job the server did not send drops the scheduled start; one use per job", |s| {
        s.file("a").schedule("a", H);
        s.report("printing", json!({"job_file": "from-usb.gcode"}));
        s.report("printing", json!({"job_file": "from-usb.gcode"}));
        s.report("paused", json!({}));
        s.report("offline", json!({}));
        s.report("printing", json!({}));
        s.report("idle", json!({}));
        s.report("printing", json!({}));
        // The queued file is recognized also when the server only now learns its name.
        s.report("printing", json!({"job_file": "bracket.gcode"}));
    });
    a.add("job_seen_while_armed", "preparing belongs to our start; printing does not", |s| {
        s.file("a").fake(json!({"upload": "hold"}));
        s.spawn("t", start_next_call()).wait_upload(1);
        s.report("preparing", json!({}));
        s.report("printing", json!({"job_file": "bracket.gcode"}));
        s.fake(json!({"upload": "ok"})).release_upload().join("t");
    });
    a.add("refresh_device", "asks the printer and settles", |s| {
        s.file("a").start().set("finished", json!({}));
        s.op("refresh_device", json!({"printer": 0}));
        s.op("refresh_device", json!({"printer": "dev_missing"}));
        s.fake(json!({"status": "unreachable"})).op("refresh_device", json!({"printer": 0}));
    });
    let watch = json!({"queue_automation": false});
    a.with("watcher_settles", "the spawned watcher polls and settles", watch.clone(), 1, |s| {
        s.spool("s", "PLA", 100.0).load("s", json!(0)).file("a").start();
        s.set("printing", json!({"progress": 0.1})).op("watch", json!({"ms": 100}));
        s.set("finished", json!({"progress": 1.0})).op("watch", json!({"ms": 100}));
    });
    a.with("watcher_status_error", "a status error is observed as offline with the error as message", watch, 1, |s| {
        s.file("a").start().fake(json!({"status": "unreachable"})).op("watch", json!({"ms": 100}));
    });
}

fn filament(a: &mut All) {
    a.add("never_below_zero", "the logged grams are the full print; the spool stops at 0", |s| {
        s.spool("s", "PLA", 20.0).load("s", json!(0)).file("a").start().report("finished", json!({"progress": 1.0}));
    });
    for how in ["stopped_on_printer", "cancelled", "error", "idle"] {
        a.add(&format!("charged_by_layer_{how}"), "a print that ends early is charged up to its layer", |s| {
            layered_run(s);
            layer(s, "printing", 2, json!({}));
            match how {
                "stopped_on_printer" => layer(s, "finished", 0, json!({"job_cancelled": true})),
                "cancelled" => {
                    s.id("cancel", "r", json!({}));
                }
                "error" => layer(s, "error", 2, json!({})),
                _ => {
                    s.report("idle", json!({}));
                }
            }
            s.restart().op("spool_history", json!({"spool": "$s"}));
        });
    }
    a.add("checkpoints", "progress rows every 5 percent of layers", |s| {
        s.spool("s", "PLA", 1000.0).load("s", json!(0)).file("a").start();
        for l in [1, 2, 5, 6, 7, 11, 11, 3, 12, 16, 200] {
            s.report("printing", json!({"layer": l, "total_layers": 100}));
        }
        s.report("printing", json!({"progress": 0.99}));
        s.restart().id("cancel", "a", json!({}));
    });
    a.add("checkpoints_by_progress", "without layers the percentage counts", |s| {
        s.file("a").start();
        for p in [0.0, 0.04, 0.05, 0.09, 0.11, 0.5, 0.2] {
            s.report("printing", json!({"progress": p}));
        }
        s.report("printing", json!({}));
        s.report("paused", json!({"progress": 0.9, "layer": 3, "total_layers": 0}));
        s.restart().report("idle", json!({}));
    });
    a.add("layer_unknown_total", "no total: the layer still counts; a layer past the end is the whole file", |s| {
        layered_run(s);
        s.report("printing", json!({"layer": 3}));
        s.id("cancel", "r", json!({}));
        s.set("idle", json!({}));
        start_layered(s, "r2");
        s.report("printing", json!({"layer": 9, "total_layers": 5, "progress": 0.1}));
        s.id("cancel", "r2", json!({}));
    });
    a.add("layer_count_differs", "a printer counting other layers falls back to the percentage", |s| {
        layered_run(s);
        s.report("printing", json!({"layer": 3, "total_layers": 40, "progress": 0.25}));
        s.id("cancel", "r", json!({}));
    });
    a.add("progress_clamped", "a percentage above 1 is 1; layer without layer marks in the file", |s| {
        s.spool("s", "PLA", 1000.0).load("s", json!(0)).file("a").start();
        s.report("printing", json!({"layer": 3, "total_layers": 4, "progress": 1.5}));
        s.id("cancel", "a", json!({}));
    });
    a.add("damaged_gcode_falls_back", "the G-code cannot be read: the percentage is used", |s| {
        layered_run(s);
        layer(s, "printing", 2, json!({"progress": 0.5}));
        s.op("tamper_blob", json!({"blob": "$layered", "text": "damaged"}));
        s.id("cancel", "r", json!({}));
        s.op("spool_history", json!({"spool": "$s"}));
    });
    a.add("reach_survives_restart", "the logged reach is used after a restart", |s| {
        layered_run(s);
        layer(s, "printing", 3, json!({}));
        layer(s, "printing", 3, json!({}));
        s.restart().report("idle", json!({}));
    });
    a.add("status_about_another_file", "another file says nothing: unknown, not zero", |s| {
        layered_run(s);
        layer(s, "printing", 4, json!({"job_file": "something-else.gcode"}));
        s.set("idle", json!({})).id("cancel", "r", json!({}));
        s.op("spool_history", json!({"spool": "$s"}));
        s.op("set_spool_weight", json!({"spool": "$s", "g": 900.0}));
        s.op("spool_history", json!({"spool": "$s"}));
    });
    a.add("same_file_with_path", "a path before the file name is the same file", |s| {
        layered_run(s);
        layer(s, "printing", 2, json!({"job_file": "/local/bracket.gcode"}));
        s.id("cancel", "r", json!({}));
    });
    a.add("use_without_spool", "logged without a spool; a queued print uses nothing", |s| {
        start_layered(s, "r");
        layer(s, "finished", 4, json!({}));
        s.file("w").id("cancel", "w", json!({"by": "agent"}));
    });
    a.add("set_weight_and_history", "weighing by hand, and the whole story of a removed spool", |s| {
        layered_run(s);
        s.op("set_spool_weight", json!({"spool": "$s", "g": 500.0, "note": " scale "}));
        s.op("set_clock", json!({"ms": 1000}));
        layer(s, "finished", 4, json!({}));
        for g in [json!(-1.0), json!(1000.5), json!("nan"), json!("inf")] {
            s.op("set_spool_weight", json!({"spool": "$s", "g": g}));
        }
        s.op("set_clock", json!({"ms": 2000}));
        s.op("set_spool_weight", json!({"spool": "$s", "g": 640.0, "note": " scale "}));
        s.op("set_spool_weight", json!({"spool": "spool_missing", "g": 1.0}));
        s.op("set_spool_weight", json!({"spool": "$s", "g": 1000.0, "note": "   ", "by": "agent"}));
        s.op("set_spool_weight", json!({"spool": "$s", "g": 0.0}));
        s.op("set_spool_weight", json!({"spool": "$s", "g": 640.0}));
        s.restart().op("set_clock", json!({"ms": 3000}));
        start_layered(s, "r2");
        layer(s, "printing", 1, json!({}));
        layer(s, "finished", 1, json!({"job_cancelled": true}));
        s.load("s", Value::Null).op("remove_spool", json!({"spool": "$s"}));
        s.op("spool_history", json!({"spool": "$s"}));
        s.op("spool_history", json!({"spool": "spool_missing"}));
    });
    a.add("history_recalculates", "wrong grams in a row are worked out again; kept when the file is gone", |s| {
        layered_run(s);
        s.id("cancel", "r", json!({}));
        start_layered(s, "r2");
        s.op("append_log", json!({"stream": {"kind": "print_request", "id": "$r2"}, "events": [
            {"type": "print_filament_used", "usage": {"request_id": "$r2", "device_id": "$printer0",
             "spool_id": "$s", "reach": {"layer": 2, "total_layers": 4, "progress": 0.9},
             "basis": "layer", "grams": 40.0}},
            {"type": "print_filament_used", "usage": {"request_id": "preq_gone", "device_id": "$printer0",
             "spool_id": "$s", "reach": {"layer": null, "total_layers": null, "progress": null},
             "basis": "progress", "grams": 5.0}}]}));
        s.op("spool_history", json!({"spool": "$s"}));
        s.op("tamper_blob", json!({"blob": "$layered", "text": "damaged"}));
        s.op("spool_history", json!({"spool": "$s"}));
    });
    for told in [true, false] {
        let name = if told { "history_old_log_with_status" } else { "history_old_log_without_status" };
        a.add(name, "old logs: a stopped print left no filament row", |s| {
            layered_run(s);
            let file = if told { json!("bracket.gcode") } else { Value::Null };
            s.op("append_log", json!({"stream": {"kind": "print_request", "id": "$r"}, "events": [
                {"type": "device_state_changed", "status": {"device_id": "$printer0", "state": "finished",
                 "ts": 0, "progress": 0.9, "layer": 2, "total_layers": 4, "remaining_s": null,
                 "nozzle_c": null, "bed_c": null, "job_file": file, "job_cancelled": true, "message": null}},
                {"type": "print_request_moved", "request_id": "$r", "to": "cancelled",
                 "reason": "stopped on the printer", "by": {"kind": "system"}},
                {"type": "filament_used", "spool_id": "$s", "grams": 10.0, "request_id": null},
                {"type": "filament_used", "spool_id": "$s", "grams": 5.0, "request_id": "$r"}]}));
            s.restart().op("spool_history", json!({"spool": "$s"}));
        });
    }
    a.with("load_spool_rules", "one spool per printer and one printer per spool", json!({}), 2, |s| {
        s.spool("a", "PLA", 1000.0).spool("b", "PLA", 1000.0);
        s.load("a", json!(0)).load("b", json!(0)).load("b", json!(0)).load("b", json!(1));
        s.load("b", Value::Null).load("b", Value::Null);
        s.op("load_spool", json!({"spool": "spool_missing", "printer": 0}));
        s.load("a", json!("dev_missing"));
        s.op("remove_spool", json!({"spool": "spool_missing"}));
        s.op("availability", json!({"printer": 1}));
    });
    a.with("spools_under_running_print", "spools cannot change under a running print", json!({}), 2, |s| {
        s.spool("a", "PLA", 1000.0).spool("b", "PLA", 1000.0).load("a", json!(0)).file("r").start();
        s.load("b", json!(0)).load("a", Value::Null).load("a", json!(1));
        s.op("remove_spool", json!({"spool": "$a"}));
        s.load("b", json!(1)).load("b", json!(0));
        s.op("set_spool_weight", json!({"spool": "$a", "g": 10.0}));
        s.op("remove_spool", json!({"spool": "$b"}));
    });
    a.add("add_spool", "validation, trimming and defaults", |s| {
        for bad in [json!({"material": " "}), json!({"initial_g": 0.0}), json!({"initial_g": -5.0}),
                    json!({"initial_g": "nan"}), json!({"initial_g": "inf"}), json!({"diameter_mm": 0.0}),
                    json!({"diameter_mm": "nan"})] {
            s.op("add_spool", bad);
        }
        s.op("add_spool", json!({"material": "  PLA  ", "color": "red", "brand": "Acme", "diameter_mm": 2.85}));
        s.op("add_spool", json!({}));
    });
    a.add("wrong_spool_at_start", "the loaded or named spool must suit the request", |s| {
        s.spool("petg", "PETG", 1000.0).load("petg", json!(0)).file("a").start();
        s.spool("lower", "pla", 1000.0).load("lower", json!(0)).start();
        s.report("finished", json!({"progress": 1.0}));
        s.spool("named", "PLA", 1000.0).file_with("b", json!({"spool": "$named"})).start();
        s.load("named", json!(0)).load("lower", json!(0)).start();
        s.load("named", json!(0)).op("remove_spool", json!({"spool": "$named"}));
        s.start().schedule("b", H);
    });
    a.add("too_little_left", "an earlier print leaves too little on the named spool", |s| {
        s.spool("s", "PLA", 90.0).load("s", json!(0)).file("first").start();
        s.file_with("next", json!({"spool": "$s"}));
        s.report("finished", json!({"progress": 1.0}));
        s.start_id("next").schedule("next", H);
        s.op("set_spool_weight", json!({"spool": "$s", "g": 52.5})).start_id("next");
    });
}

fn scheduling(a: &mut All) {
    a.add("scheduled_start", "waits for its time and survives a restart", |s| {
        s.file("a").schedule("a", H).restart().due(H - 1).due(H);
    });
    a.add("schedule_refusals", "confirmations, time, printer, request", |s| {
        s.file("a");
        s.id("schedule_start", "a", json!({"at_ms": H, "bed_clear": false}));
        s.id("schedule_start", "a", json!({"at_ms": H, "filament_loaded": false}));
        s.schedule("a", -60_000).schedule("a", 100 * H).schedule("a", 48 * H + 60_000);
        s.op("schedule_start", json!({"id": "preq_missing", "at_ms": H}));
        s.set("printing", json!({"progress": 0.5})).schedule("a", H);
        s.set("paused", json!({})).schedule("a", H);
        s.set("preparing", json!({})).schedule("a", H);
        s.set("idle", json!({})).file("b").start_id("b").schedule("a", H);
        s.schedule("b", H);
        s.report("finished", json!({})).schedule("b", H);
    });
    for state in ["offline", "busy", "error", "finished"] {
        a.add(&format!("schedule_on_{state}_printer"), "a printer without a job can be scheduled", |s| {
            s.file("a").set(state, json!({})).schedule("a", 48 * H - 60_000);
        });
    }
    a.add("schedule_silent_printer", "an unreachable printer is fine; a removed one is not", |s| {
        s.file("a").fake(json!({"status": "unreachable"})).schedule("a", H);
        s.op("unregister_printer", json!({"printer": 0})).schedule("a", H).due(H).due(2 * H);
    });
    a.with("automation_disabled", "saved starts are called off; the queue stays", json!({}), 1, |s| {
        s.file("a").schedule("a", H);
        s.op("restart", json!({"config": {"queue_automation": false}}));
        s.op("stage_queue", json!({})).due(H).schedule("a", H);
        s.op("restart", json!({"config": {"queue_automation": true}})).due(H);
    });
    a.add("schedule_takes_the_confirmed_request", "not the first in the queue; a new schedule replaces", |s| {
        s.file("a").file("b").schedule("a", H);
        s.id("schedule_start", "b", json!({"at_ms": H, "level_bed": true}));
        s.due(H);
    });
    a.add("unschedule", "dropped with the reason given", |s| {
        s.file("a").op("unschedule", json!({"printer": 0, "reason": "changed my mind"}));
        s.schedule("a", H).op("unschedule", json!({"printer": 0, "reason": "changed my mind"})).due(H);
    });
    a.add("schedule_dropped_other_start_or_cancel", "another print or a cancel ends it", |s| {
        s.file("a").file("b").schedule("b", H).start_id("a");
        s.report("finished", json!({"progress": 1.0})).schedule("b", H).id("cancel", "b", json!({}));
    });
    for staging in [false, true] {
        let name = if staging { "schedule_job_seen_by_staging" } else { "schedule_job_seen_by_due" };
        a.add(name, "a job seen only by the queue voids the clear bed", |s| {
            s.file("a").schedule("a", H).set("printing", json!({"progress": 0.9}));
            if staging {
                s.op("stage_queue", json!({}));
            } else {
                s.due(H);
            }
            s.set("finished", json!({"progress": 1.0})).due(H + 5000);
        });
    }
    a.add("schedule_retries_then_drops", "tried while the window is open, then dropped with the last reason", |s| {
        s.file("a").schedule("a", H).set("offline", json!({}));
        s.due(H).due(H + 900_000).set("idle", json!({})).due(H + 900_001);
    });
    a.add("schedule_starts_at_window_end", "exactly at the end of the window it still starts", |s| {
        s.file("a").schedule("a", H).due(H + 900_000);
    });
    a.add("schedule_missed", "nobody tried: the server was not running", |s| {
        s.file("a").schedule("a", H).restart().due(2 * H);
    });
    a.add("schedule_blocked_reason_cleared", "a new schedule forgets the old reason", |s| {
        s.file("a").file("b").schedule("a", H).set("offline", json!({})).due(H);
        s.schedule("b", 2 * H).due(3 * H);
    });
    a.add("scheduled_send_fails", "a scheduled start whose send fails is not tried again", |s| {
        s.file("a").schedule("a", H).fake(json!({"upload": "unreachable"})).due(H);
        s.fake(json!({"upload": "ok"})).due(H + 5000);
    });
    a.add("schedule_wrong_spool_at_time", "the spool changed: blocked, then dropped", |s| {
        s.file("a").schedule("a", H).spool("s", "PETG", 500.0).load("s", json!(0)).due(H).due(2 * H);
    });
    a.add("staging", "queued files are put on a free printer once", |s| {
        s.file("a").file("b").set("printing", json!({"progress": 0.5})).op("stage_queue", json!({}));
        s.set("finished", json!({"progress": 1.0})).op("stage_queue", json!({})).op("stage_queue", json!({}));
        s.start().op("stage_queue", json!({})).report("finished", json!({"progress": 1.0}));
        s.file("c").op("stage_queue", json!({})).restart().op("stage_queue", json!({}));
    });
    for taken in [false, true] {
        let name = if taken { "staging_printer_taken" } else { "staging_request_cancelled" };
        a.add(name, "the queue and printer are checked again between files", |s| {
            s.file("a").file("b").file("c").fake(json!({"upload": "hold"}));
            s.spawn("t", json!({"op": "stage_queue"})).wait_upload(1);
            s.id("cancel", "b", json!({}));
            if taken {
                s.set("printing", json!({"progress": 0.1}));
            }
            s.fake(json!({"upload": "ok"})).release_upload().join("t");
        });
    }
    a.add("staging_retry_waits", "a failed upload is not retried before stage_retry", |s| {
        s.file("a").file("b").fake(json!({"upload": "unreachable"})).op("stage_queue", json!({}));
        s.fake(json!({"upload": "ok"})).op("stage_queue", json!({}));
        s.restart().op("stage_queue", json!({}));
    });
    a.with("staging_retry_at_once", "with no retry delay the next tick tries again", json!({"stage_retry_ms": 0}), 1, |s| {
        s.file("a").fake(json!({"upload": "unreachable"})).op("stage_queue", json!({}));
        s.fake(json!({"upload": "ok"})).op("stage_queue", json!({}));
    });
    a.add("staging_damaged_file", "a damaged file is skipped, the next one still goes", |s| {
        s.file("a").file("b").op("tamper_blob", json!({"blob": "$a_gcode", "text": "x"}));
        s.op("stage_queue", json!({}));
    });
    a.add("staging_after_failed_start", "after a failed start the file waits stage_retry", |s| {
        s.file("a").fake(json!({"upload": "unreachable"})).start();
        s.fake(json!({"upload": "ok"})).op("stage_queue", json!({}));
    });
    a.add("restart_every_state", "a seeded log with every state, an unknown row and a saved schedule", |s| {
        s.blob("g", "G28\n");
        seed(s, "preq_drafted", &[]);
        seed(s, "preq_queued", &["queued"]);
        seed(s, "preq_old_review", &["awaiting_review"]);
        seed(s, "preq_armed", &["queued", "armed"]);
        seed(s, "preq_running", &["queued", "armed", "running"]);
        seed(s, "preq_done", &["queued", "armed", "running", "done"]);
        seed(s, "preq_failed", &["queued", "armed", "failed"]);
        seed(s, "preq_cancelled", &["queued", "cancelled"]);
        seed(s, "preq_declined", &["awaiting_review", "declined"]);
        seed(s, "preq_expired", &["awaiting_review", "expired"]);
        s.op("append_log", json!({"stream": {"kind": "server"}, "events": [
            {"type": "server_started", "version": "0.1.0"},
            {"type": "from_the_future", "x": 1},
            {"type": "print_start_scheduled", "start": {"device_id": "$printer0", "request_id": "preq_queued",
             "at": 0, "level_bed": false}}]}));
        s.restart();
    });
    a.add("restart_while_running", "a restarted server keeps the running print and settles it", |s| {
        s.file("a").start().report("printing", json!({"progress": 0.5})).restart();
        s.start().report("printing", json!({"progress": 0.99})).report("idle", json!({}));
    });
    a.add("restart_while_sending", "armed at shutdown is failed on open", |s| {
        s.file("a").file("b").schedule("b", H).fake(json!({"upload": "hold"}));
        s.spawn("t", start_next_call()).wait_upload(1);
        // The process dies here: the send never comes back.
        s.op("forget", json!({"task": "t"}));
        s.restart();
        s.fake(json!({"upload": "ok"})).start().start_id("b").report("finished", json!({"progress": 1.0})).start();
    });
}
