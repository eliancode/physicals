//! Records run scenarios against a fake simulator (shell scripts plus a receipt), as `tests/runs.rs` does.
//! `cargo run --release -p physical-sims --example golden_runs` (no network, about a minute).

mod support;

use physical_sims::*;
use serde_json::{Value, json};
use std::fs;
use std::os::unix::fs::PermissionsExt;
use std::path::PathBuf;
use std::time::{Duration, Instant};
use support::*;

const SCRIPTS: &[(&str, &str)] = &[
    (
        "work",
        "#!/bin/sh\necho 'out line'\necho 'err line' >&2\necho hi > created.txt\necho more >> input.txt\n",
    ),
    ("sleepy", "#!/bin/sh\nsleep 30\n"),
    ("fail", "#!/bin/sh\necho boom >&2\nexit 3\n"),
    ("envprint", "#!/bin/sh\nenv -0 | tr '\\0' '\\n' | sort\n"),
    (
        "args",
        "#!/bin/sh\nfor a in \"$@\"; do printf '[%s]\\n' \"$a\"; done\npwd\ncat; echo stdin-closed\n",
    ),
    ("selfkill", "#!/bin/sh\nkill -KILL $$\n"),
    ("selfterm", "#!/bin/sh\nkill -TERM $$\n"),
    (
        "stubborn",
        "#!/bin/sh\ntrap '' TERM\necho ready\nwhile :; do sleep 1; done\n",
    ),
    (
        "polite",
        "#!/bin/sh\ntrap 'echo got-term; exit 0' TERM\necho ready\nsleep 30 & wait\n",
    ),
    (
        "orphan",
        "#!/bin/sh\n(trap '' TERM; sleep 30) &\nsleep 30\n",
    ),
    (
        "loglong",
        "#!/bin/sh\ni=1; while [ $i -le 60 ]; do echo line $i; i=$((i+1)); done\n",
    ),
    (
        "logwide",
        "#!/bin/sh\nprintf 'a%.0s' $(seq 1 450); echo\nprintf '\\303\\251%.0s' $(seq 1 450); echo\nprintf 'crlf\\r\\nbad \\377\\376 utf8\\n\\n\\nno newline at end'\n",
    ),
    (
        "loghuge",
        "#!/bin/sh\nhead -c 300000 /dev/zero | tr '\\0' 'z'; echo; echo last\n",
    ),
    (
        "manyfiles",
        "#!/bin/sh\ni=100; while [ $i -lt 350 ]; do : > f$i; i=$((i+1)); done\n",
    ),
    (
        "tree",
        "#!/bin/sh\nmkdir -p .git d1/d2/d3/d4/d5/d6/d7\necho x > .git/hidden\necho x > d1/d2/d3/d4/d5/d6/at-depth-6\necho x > d1/d2/d3/d4/d5/d6/d7/at-depth-7\necho x > .dotfile\nln -s input.txt link\nmkfifo pipe\necho x > 'a b'\necho x > Z\necho x > a-b\nmkdir a; echo x > a/b\nrm gone.txt\ntouch -d '2001-01-01' touched.txt\n",
    ),
];

fn entry_toml(id: &str, version: &str) -> String {
    let programs: Vec<String> = SCRIPTS.iter().map(|(n, _)| format!("\"{n}\"")).collect();
    format!(
        "id = \"{id}\"\nname = \"Fake {id}\"\nversion = \"{version}\"\nsummary = \"A stand-in.\"\ndomains = [\"fea\"]\nhomepage = \"https://example.invalid\"\nlicense = \"MIT\"\ngpu = \"none\"\napprox_size_mb = 1\nplatforms = [\"linux-64\"]\nchannels = [\"conda-forge\"]\nspecs = [\"{id} =={version}\"]\nprograms = [{}, \"missing\", \"not-executable\"]\n[results]\nformats = [\"vtu\"]\nhow = \"Test.\"\n[check]\nprogram = \"work\"\nargs = []\nexpect = \"1\"\n[usage]\nnotes = \"Test.\"\n",
        programs.join(", ")
    )
}

struct Fx {
    root: PathBuf,
    store: Store,
    work: PathBuf,
}

fn install_fake(store: &Store, id: &str, version: &str) {
    let bin = store.env_dir(id).join("bin");
    fs::create_dir_all(&bin).unwrap();
    for (name, body) in SCRIPTS {
        fs::write(bin.join(name), body).unwrap();
        fs::set_permissions(bin.join(name), fs::Permissions::from_mode(0o755)).unwrap();
    }
    fs::write(bin.join("not-executable"), "data").unwrap();
    Receipt {
        id: id.into(),
        catalog_version: version.into(),
        specs: vec![format!("{id} =={version}")],
        packages: vec![],
        installed_at: "2026-12-08T10:00:00+00:00".into(),
        check_output: "fake".into(),
        size_bytes: 0,
        exclusive_bytes: 0,
    }
    .write_atomic(&store.receipt_path(id))
    .unwrap();
}

fn fixture() -> Fx {
    let root = scratch("runs");
    let store = Store::new(root.join("sims"));
    store.ensure_dirs().unwrap();
    install_fake(&store, "fake", "1.0");
    install_fake(&store, "old", "0.9");
    fs::create_dir_all(store.env_dir("half")).unwrap();
    let work = root.join("work");
    fs::create_dir_all(&work).unwrap();
    for f in ["input.txt", "gone.txt", "touched.txt"] {
        fs::write(work.join(f), "before\n").unwrap();
    }
    Fx { root, store, work }
}

fn catalog() -> Catalog {
    let files: Vec<(String, String)> = [
        ("fake", "1.0"),
        ("ghost", "1.0"),
        ("old", "1.0"),
        ("half", "1.0"),
    ]
    .iter()
    .map(|(id, v)| (format!("{id}.toml"), entry_toml(id, v)))
    .collect();
    let refs: Vec<(&str, &str)> = files
        .iter()
        .map(|(a, b)| (a.as_str(), b.as_str()))
        .collect();
    Catalog::from_sources(&refs).unwrap()
}

fn req(f: &Fx, program: &str, timeout_s: f64) -> RunRequest {
    RunRequest {
        simulator: "fake".into(),
        program: program.into(),
        args: vec![],
        cwd: f.work.clone(),
        timeout: Duration::from_secs_f64(timeout_s),
        purpose: Purpose {
            question: "  Does it work?  ".into(),
            decision: "If not, fix it.".into(),
            assumptions: "A test.\n".into(),
        },
    }
}

/// Replaces the scratch root and the fields that differ from run to run.
fn scrub(f: &Fx, value: impl serde::Serialize) -> Value {
    let text = serde_json::to_string(&value)
        .unwrap()
        .replace(&f.root.display().to_string(), "{ROOT}");
    let mut v: Value = serde_json::from_str(&text).unwrap();
    walk(&mut v);
    v
}

fn walk(v: &mut Value) {
    match v {
        Value::Object(map) => {
            let run_id = map
                .get("id")
                .and_then(Value::as_str)
                .filter(|s| s.starts_with("run_") && !s.starts_with("run_fixed"))
                .map(str::to_string);
            for (k, x) in map.iter_mut() {
                match k.as_str() {
                    "pid" | "pid_start_time" | "duration_s" if !x.is_null() => {
                        *x = json!(format!("<{k}>"))
                    }
                    "started_at" | "ended_at"
                        if !x.is_null() && !x.as_str().unwrap_or("").starts_with("2026-12-08") =>
                    {
                        *x = json!(format!("<{k}>"))
                    }
                    _ => walk(x),
                }
            }
            if let Some(id) = run_id {
                let text = serde_json::to_string(&map)
                    .unwrap()
                    .replace(&id, "<run_id>");
                *map = serde_json::from_str(&text).unwrap();
            }
        }
        Value::Array(a) => a.iter_mut().for_each(walk),
        _ => {}
    }
}

fn request_json(f: &Fx, r: &RunRequest) -> Value {
    let mut v = scrub(f, r);
    if r.args.is_empty() {
        v["args"] = json!([]);
    }
    v
}

#[tokio::main]
async fn main() {
    // A fixed host environment: only these reach the runs.
    // SAFETY: before any other thread does work.
    unsafe {
        for (k, _) in std::env::vars_os() {
            std::env::remove_var(k);
        }
        std::env::set_var("PATH", "/usr/bin:/bin");
        std::env::set_var("HOME", "/home/golden");
        std::env::set_var("LANG", "C.UTF-8");
        std::env::set_var("SECRET_TOKEN", "must-not-reach-a-run");
    }
    let mut out = Vec::new();

    // Runs that end by themselves or by their time limit.
    for (name, program, timeout, args) in [
        ("succeeded_with_changed_files", "work", 600.0, vec![]),
        ("failed_exit_3", "fail", 600.0, vec![]),
        ("environment_of_a_run", "envprint", 600.0, vec![]),
        (
            "arguments_cwd_and_stdin",
            "args",
            600.0,
            vec!["-a", "b c", "$HOME", "", "é"],
        ),
        ("died_by_sigkill", "selfkill", 600.0, vec![]),
        ("died_by_sigterm", "selfterm", 600.0, vec![]),
        ("timed_out", "sleepy", 1.0, vec![]),
        ("timed_out_fractional", "sleepy", 0.5, vec![]),
        ("timed_out_but_exits_0_on_term", "polite", 1.0, vec![]),
        (
            "timed_out_ignoring_term_gets_kill_after_10s",
            "stubborn",
            1.0,
            vec![],
        ),
        (
            "timed_out_child_ignoring_term_outlives_leader",
            "orphan",
            1.0,
            vec![],
        ),
        ("log_more_than_40_lines", "loglong", 600.0, vec![]),
        ("log_long_lines_crlf_and_bad_utf8", "logwide", 600.0, vec![]),
        ("log_over_256_kib", "loghuge", 600.0, vec![]),
        ("files_changed_truncated_at_200", "manyfiles", 600.0, vec![]),
        ("files_scan_rules", "tree", 600.0, vec![]),
    ] {
        let f = fixture();
        let m = RunManager::new(f.store.clone(), catalog(), 2);
        let mut r = req(&f, program, timeout);
        r.args = args.iter().map(|s| s.to_string()).collect();
        let began = Instant::now();
        let started = m.start(r.clone()).await.unwrap();
        let running = scrub(&f, &started);
        let mut view = m.wait(&started.id, Duration::from_secs(30)).await.unwrap();
        let took = began.elapsed().as_secs_f64();
        if name == "environment_of_a_run" {
            view.stdout_tail
                .retain(|l| !l.starts_with("SHLVL=") && !l.starts_with("_="));
        }
        let script = SCRIPTS.iter().find(|(n, _)| *n == program).unwrap().1;
        out.push(json!({"name": name, "script": script, "request": request_json(&f, &r), "started_record": running,
            "final_view": scrub(&f, &view), "about_seconds": (took * 2.0).round() / 2.0}));
        println!("{name}: {} in {took:.1}s", view.record.state.as_str());
    }

    // Cancel, and cancel again.
    for (name, program) in [
        ("cancelled", "sleepy"),
        ("cancelled_exits_0_on_term", "polite"),
        ("cancelled_ignoring_term", "stubborn"),
    ] {
        let f = fixture();
        let m = RunManager::new(f.store.clone(), catalog(), 2);
        let started = m.start(req(&f, program, 600.0)).await.unwrap();
        tokio::time::sleep(Duration::from_millis(300)).await;
        let began = Instant::now();
        let view = m.cancel(&started.id).await.unwrap();
        let took = began.elapsed().as_secs_f64();
        let again = m
            .cancel(&started.id)
            .await
            .unwrap_err()
            .to_string()
            .replace(&started.id, "<run_id>");
        out.push(json!({"name": name, "script": SCRIPTS.iter().find(|(n, _)| *n == program).unwrap().1,
            "action": "start, wait 0.3 s, cancel, cancel", "final_view": scrub(&f, &view), "second_cancel_error": again, "about_seconds": took.round()}));
        println!("{name}: {took:.1}s");
    }

    // Another process (a second manager) over the same store: wait, parallel limit, cancel.
    {
        let f = fixture();
        let owner = RunManager::new(f.store.clone(), catalog(), 1);
        let other = RunManager::new(f.store.clone(), catalog(), 1);
        let started = owner.start(req(&f, "sleepy", 600.0)).await.unwrap();
        let waiting = other
            .wait(&started.id, Duration::from_millis(300))
            .await
            .unwrap();
        let limit = other
            .start(req(&f, "work", 600.0))
            .await
            .unwrap_err()
            .to_string()
            .replace(&started.id, "<run_id>");
        let entry = catalog().get("fake").unwrap().clone();
        let uninstall_busy = uninstall(&f.store, &entry).unwrap_err().to_string();
        let gc_while_running = gc(&f.store).map(|_| "allowed").unwrap_or("refused");
        let cancelled = other.cancel(&started.id).await.unwrap();
        tokio::time::sleep(Duration::from_millis(500)).await;
        let owners = owner.get(&started.id).unwrap();
        out.push(json!({"name": "other_process", "action": "A starts; B waits 0.3 s, is refused a second run (limit 1), cancels; A reads again",
            "b_wait_view": scrub(&f, &waiting), "b_start_error": limit, "uninstall_while_running_error": uninstall_busy,
            "gc_while_running": gc_while_running, "b_cancel_view": scrub(&f, &cancelled), "a_view_after": scrub(&f, &owners)}));
    }

    // Records left behind by a process that is gone.
    {
        let f = fixture();
        let m = RunManager::new(f.store.clone(), catalog(), 2);
        let mut child = std::process::Command::new("true").spawn().unwrap();
        let dead = child.id();
        child.wait().unwrap();
        let template = |id: &str, pid: Option<u32>, start: Option<u64>| {
            json!({"id": id, "simulator": "fake", "simulator_version": "1.0", "program": "work", "args": [], "cwd": f.work,
                "state": "running", "pid": pid, "pid_start_time": start, "started_at": "2026-12-08T10:00:00.000Z",
                "ended_at": null, "duration_s": null, "exit_code": null, "signal": null, "timeout_s": 600.0,
                "warning": null, "files_changed": [], "files_changed_truncated": false})
        };
        let mut cases = Vec::new();
        for (name, id, pid, start) in [
            ("pid_gone", "run_fixed1", Some(dead), Some(1)),
            (
                "pid_reused",
                "run_fixed2",
                Some(std::process::id()),
                Some(1),
            ),
            ("no_pid", "run_fixed3", None, None),
        ] {
            let dir = f.store.runs_dir().join(id);
            fs::create_dir_all(&dir).unwrap();
            let before = template(id, pid, start);
            fs::write(dir.join("run.json"), serde_json::to_vec(&before).unwrap()).unwrap();
            let view = m.get(id).unwrap();
            let on_disk = fs::read_to_string(dir.join("run.json"))
                .unwrap()
                .replace(&f.root.display().to_string(), "{ROOT}");
            let cancel = m.cancel(id).await.unwrap_err().to_string();
            cases.push(json!({"name": name, "record_before": scrub(&f, &before), "view": scrub(&f, &view), "run_json_after": on_disk, "cancel_error": cancel}));
        }
        fs::create_dir_all(f.store.runs_dir().join("run_broken")).unwrap();
        fs::write(f.store.runs_dir().join("run_broken/run.json"), "{").unwrap();
        fs::create_dir_all(f.store.runs_dir().join("not-a-run")).unwrap();
        let broken = m
            .get("run_broken")
            .unwrap_err()
            .to_string()
            .replace(&f.root.display().to_string(), "{ROOT}");
        let listed: Vec<String> = m.list(10).unwrap().into_iter().map(|r| r.id).collect();
        out.push(
            json!({"name": "lost_runs", "cases": cases, "get_unreadable_record_error": broken,
            "list_skips_unreadable_and_foreign_folders": listed.len()}),
        );
    }

    // Refusals, in the order `start` checks them. Nothing may be created.
    {
        let f = fixture();
        let m = RunManager::new(f.store.clone(), catalog(), 2);
        let mut cases = Vec::new();
        let mut add = |name: &str, r: RunRequest| cases.push((name.to_string(), r));
        let base = || req(&f, "work", 600.0);
        add(
            "unknown_simulator",
            RunRequest {
                simulator: "nastran".into(),
                ..base()
            },
        );
        for (name, q, d, a) in [
            ("purpose_blank_question", "  ", "d", "a"),
            ("purpose_empty_all", "", "", ""),
            (
                "purpose_too_long",
                &"q".repeat(201)[..],
                &"d".repeat(201)[..],
                &"a".repeat(401)[..],
            ),
        ] {
            add(
                name,
                RunRequest {
                    purpose: Purpose {
                        question: q.into(),
                        decision: d.into(),
                        assumptions: a.into(),
                    },
                    ..base()
                },
            );
        }
        add(
            "not_installed",
            RunRequest {
                simulator: "ghost".into(),
                ..base()
            },
        );
        add(
            "broken_env_without_receipt",
            RunRequest {
                simulator: "half".into(),
                ..base()
            },
        );
        for p in ["/bin/sh", "bin/work", "", ".", ".."] {
            add(&format!("program_not_bare:{p}"), req(&f, p, 600.0));
        }
        add("program_not_allowed", req(&f, "rm", 600.0));
        add("program_allowed_but_missing", req(&f, "missing", 600.0));
        add(
            "program_allowed_but_not_executable",
            req(&f, "not-executable", 600.0),
        );
        add(
            "cwd_relative",
            RunRequest {
                cwd: "relative".into(),
                ..base()
            },
        );
        add(
            "cwd_missing",
            RunRequest {
                cwd: f.work.join("missing"),
                ..base()
            },
        );
        add(
            "cwd_is_a_file",
            RunRequest {
                cwd: f.work.join("input.txt"),
                ..base()
            },
        );
        add("timeout_zero", req(&f, "work", 0.0));
        add("timeout_over_24h", req(&f, "work", 86401.0));
        let mut recorded = Vec::new();
        for (name, r) in cases {
            let e = m
                .start(r.clone())
                .await
                .unwrap_err()
                .to_string()
                .replace(&f.root.display().to_string(), "{ROOT}");
            recorded.push(json!({"name": name, "request": request_json(&f, &r), "error": e}));
        }
        let mut ids = Vec::new();
        for id in [
            "../etc",
            "run_Upper",
            "run_",
            "nope",
            &format!("run_{}", "a".repeat(65))[..],
            "run_nothere0001",
        ] {
            ids.push(json!({"id": id, "error": m.get(id).unwrap_err().to_string()}));
        }
        let created = fs::read_dir(f.store.runs_dir()).unwrap().count();
        out.push(json!({"name": "refusals", "cases": recorded, "bad_run_ids": ids, "run_folders_created": created}));
    }

    // An outdated install still runs, with a warning.
    {
        let f = fixture();
        let m = RunManager::new(f.store.clone(), catalog(), 2);
        let mut r = req(&f, "work", 600.0);
        r.simulator = "old".into();
        let started = m.start(r).await.unwrap();
        let view = m.wait(&started.id, Duration::from_secs(20)).await.unwrap();
        out.push(json!({"name": "outdated_install_runs_with_warning", "final_view": scrub(&f, &view),
            "run_json": fs::read_to_string(f.store.runs_dir().join(&started.id).join("run.json")).unwrap()
                .replace(&started.id, "<run_id>").replace(&f.root.display().to_string(), "{ROOT}")}));
    }

    // Request deserialization defaults.
    {
        let parsed: RunRequest =
            serde_json::from_value(json!({"simulator": "fake", "program": "work", "cwd": "/w",
            "purpose": {"question": "q", "decision": "d", "assumptions": "a"}}))
            .unwrap();
        out.push(
            json!({"name": "request_defaults", "parsed": serde_json::to_value(parsed).unwrap()}),
        );
    }

    write_json("runs.json", &json!(out));
    let _ = fs::remove_dir_all(format!("{SCRATCH}/runs"));
}
