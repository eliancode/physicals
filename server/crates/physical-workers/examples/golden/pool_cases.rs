//! The worker pool, as scripts run against `pool/stub_worker.py`.

use crate::{error_json, write_json};
use physical_workers::{PoolConfig, WorkerCaller, WorkerPool, WorkerSpec};
use serde_json::{Value, json};
use std::collections::HashMap;
use std::path::Path;
use std::sync::Arc;
use std::time::{Duration, Instant};

fn alive(pid: u32) -> bool {
    std::fs::read_to_string(format!("/proc/{pid}/stat"))
        .is_ok_and(|s| !s.rsplit(')').next().unwrap().trim_start().starts_with('Z'))
}

async fn dies(pid: u32) -> bool {
    for _ in 0..100 {
        if !alive(pid) {
            return false;
        }
        tokio::time::sleep(Duration::from_millis(10)).await;
    }
    true
}

fn call_step(method: &str, params: Value) -> Value {
    json!({"op": "call", "worker": "stub", "method": method, "params": params, "timeout_ms": 20_000})
}
fn with(mut v: Value, key: &str, x: Value) -> Value {
    v[key] = x;
    v
}

async fn call(pool: Arc<WorkerPool>, step: Value, scratch: String) -> (Value, Duration) {
    let params: Value = serde_json::from_str(&step["params"].to_string().replace("$DIR", &scratch)).unwrap();
    let params = match step["params_bytes"].as_u64() {
        Some(n) => json!("x".repeat(n as usize)),
        None => params,
    };
    let started = Instant::now();
    let r = pool
        .call(
            step["worker"].as_str().unwrap(),
            step["method"].as_str().unwrap(),
            params,
            Duration::from_millis(step["timeout_ms"].as_u64().unwrap()),
        )
        .await;
    let r = match r {
        Ok(v) => json!({"ok": v}),
        Err(e) => {
            let mut e = error_json(&e);
            e["text"] = json!(e["text"].as_str().unwrap().replace(&scratch, "$DIR"));
            json!({"error": e})
        }
    };
    (r, started.elapsed())
}

pub async fn run(dir: &Path, scratch: &Path) {
    let root = scratch.join("pool");
    std::fs::create_dir_all(&root).unwrap();
    std::fs::copy(dir.join("stub_worker.py"), root.join("stub_worker.py")).unwrap();
    let dirs = root.display().to_string();

    let c = call_step;
    let echo = || c("echo", json!("again"));
    let pid = || json!({"op": "pid", "worker": "stub"});
    let spawn = |label: &str, step: Value| json!({"op": "spawn", "as": label, "call": step});
    let join = |label: &str| json!({"op": "join", "task": label});
    let pidfile = || json!({"pidfile": "$DIR/child.pid"});
    let child = |_: ()| json!({"op": "child_alive", "pidfile": "child.pid"});
    let timeout = |method: &str, params: Value, ms: u64| with(c(method, params), "timeout_ms", json!(ms));

    let scenarios: Vec<(&str, u64, u64, Vec<Value>)> = vec![
        ("wire_format", 250, 30_000, vec![
            c("line", json!({"b": 1, "a": [true, null, 1.5, "\u{e4}\n\"x\""]})), c("line", Value::Null), c("line", json!(7)),
        ]),
        ("replies", 250, 30_000, vec![
            pid(), c("echo", json!({"hello": "world"})), pid(), c("fail", json!({"message": "no"})), pid(),
            c("nope", json!({})), c("raw", json!({"error": null, "result": 1})), c("raw", json!({})),
            c("raw", json!({"error": {"code": 5, "why": "x"}})), c("raw", json!({"error": 0, "result": 1})),
            c("raw", json!({"error": false})), c("raw", json!({"error": ""})), c("garbage", Value::Null), pid(),
        ]),
        ("many_in_flight_answered_out_of_order", 250, 30_000, vec![
            spawn("slow", c("later", json!({"seconds": 0.4, "n": 1}))), spawn("fast", c("later", json!({"seconds": 0.05, "n": 2}))),
            join("fast"), join("slow"),
        ]),
        ("timeout_kills_the_group", 10, 50, vec![
            c("spawn", pidfile()), child(()), pid(), timeout("sleep", json!({"seconds": 30}), 300), pid(), child(()), echo(), pid(),
        ]),
        ("timeout_fails_the_other_calls", 10, 50, vec![
            echo(), spawn("other", c("sleep", json!({"seconds": 30}))), timeout("echo", json!(1), 300), join("other"), echo(),
        ]),
        ("timeout_not_reading_stdin", 10, 50, vec![
            spawn("busy", timeout("sleep", json!({"seconds": 30}), 2000)),
            with(timeout("echo", Value::Null, 300), "params_bytes", json!(4_000_000)), join("busy"), echo(),
        ]),
        ("crash", 10, 50, vec![echo(), pid(), c("crash", json!({})), pid(), echo(), pid()]),
        ("crash_with_stderr_tail", 10, 50, vec![
            c("stderr", json!({"lines": 3})), c("crash", json!({"code": 7})), c("crash", json!({"lines": 25, "code": 0})),
        ]),
        ("signal", 10, 50, vec![c("signal", json!({}))]),
        ("closed_stdout_is_a_crash", 10, 50, vec![c("close_stdout", json!({})), echo()]),
        ("crash_fails_every_call_in_flight", 10, 50, vec![
            spawn("a", c("later", json!({"seconds": 30}))), spawn("b", c("later", json!({"seconds": 30}))), c("crash", json!({})), join("a"), join("b"),
        ]),
        ("crash_kills_the_group", 10, 50, vec![c("spawn_and_crash", pidfile()), child(())]),
        ("backoff_doubles_and_is_capped", 200, 600, vec![
            c("crash", json!({})), with(c("crash", json!({})), "min_ms", json!(200)),
            with(c("crash", json!({})), "min_ms", json!(400)), with(c("crash", json!({})), "min_ms", json!(600)),
            with(echo(), "min_ms", json!(600)),
            // A good reply resets the count.
            c("crash", json!({})), with(echo(), "min_ms", json!(200)),
        ]),
        ("reported_error_does_not_reset_backoff", 200, 5000, vec![
            c("crash", json!({})), with(c("fail", json!({"message": "x"})), "min_ms", json!(200)),
            c("crash", json!({})), with(echo(), "min_ms", json!(400)),
        ]),
        ("timeout_during_backoff", 2000, 2000, vec![
            c("crash", json!({})), timeout("echo", json!(1), 200), with(echo(), "min_ms", json!(1500)),
        ]),
        ("timeout_is_not_a_crash", 3000, 3000, vec![
            timeout("sleep", json!({"seconds": 30}), 300), echo(),
        ]),
        ("unavailable", 250, 30_000, vec![
            with(echo(), "worker", json!("nobody")), with(echo(), "worker", json!("ghost")),
            with(echo(), "worker", json!("empty")), with(echo(), "worker", json!("plain")),
            with(echo(), "worker", json!("bad_cwd")), json!({"op": "names"}),
        ]),
        ("register_replaces_and_kills", 250, 30_000, vec![
            echo(), pid(), json!({"op": "register", "worker": "stub"}), pid(), echo(), pid(),
        ]),
        ("drop_kills_the_group", 250, 30_000, vec![c("spawn", pidfile()), pid(), json!({"op": "drop"}), child(())]),
    ];

    let spec = |name: &str| {
        let command: Vec<String> = match name {
            "stub" => vec!["python3".into(), format!("{dirs}/stub_worker.py")],
            "ghost" => vec!["/nonexistent/physical-worker-binary".into()],
            "plain" => vec![format!("{dirs}/stub_worker.py")],
            "bad_cwd" => vec!["python3".into()],
            _ => vec![],
        };
        WorkerSpec { name: name.into(), command, cwd: (name == "bad_cwd").then(|| "/nonexistent".into()) }
    };

    let mut out = Vec::new();
    for (name, base, max, steps) in scenarios {
        let _ = std::fs::remove_file(root.join("child.pid"));
        let specs = if name == "unavailable" { vec!["stub", "ghost", "empty", "plain", "bad_cwd"] } else { vec!["stub"] };
        let config = PoolConfig { backoff_base: Duration::from_millis(base), backoff_max: Duration::from_millis(max) };
        let mut pool = Some(Arc::new(WorkerPool::with_config(specs.into_iter().map(spec), config)));
        let mut tasks = HashMap::new();
        let mut last_pid: Option<u32> = None;
        let mut done = Vec::new();
        for step in steps {
            let result = match step["op"].as_str().unwrap() {
                "call" => {
                    let (r, took) = call(pool.clone().unwrap(), step.clone(), dirs.clone()).await;
                    if let Some(min) = step["min_ms"].as_u64() {
                        // Less a little: the wait counts from the crash, not from this call.
                        assert!(took.as_millis() as u64 + 50 >= min, "{name}: waited {took:?}, not {min} ms");
                    }
                    r
                }
                "spawn" => {
                    let task = tokio::spawn(call(pool.clone().unwrap(), step["call"].clone(), dirs.clone()));
                    tokio::time::sleep(Duration::from_millis(150)).await;
                    tasks.insert(step["as"].as_str().unwrap().to_owned(), task);
                    Value::Null
                }
                "join" => tasks.remove(step["task"].as_str().unwrap()).unwrap().await.unwrap().0,
                "pid" => {
                    // The reader task notices an exit a moment later.
                    tokio::time::sleep(Duration::from_millis(50)).await;
                    let now = pool.as_ref().unwrap().pid("stub").await;
                    let r = json!({"running": now.is_some(), "same_as_last_running": now.is_some() && now == last_pid});
                    last_pid = now.or(last_pid);
                    r
                }
                "child_alive" => {
                    let file = root.join(step["pidfile"].as_str().unwrap());
                    let pid: u32 = std::fs::read_to_string(file).unwrap().trim().parse().unwrap();
                    if step_expects_alive(&done) { json!(alive(pid)) } else { json!(dies(pid).await) }
                }
                "names" => json!(pool.as_ref().unwrap().names()),
                "register" => {
                    pool.as_ref().unwrap().register(spec(step["worker"].as_str().unwrap()));
                    Value::Null
                }
                "drop" => {
                    pool = None;
                    if let Some(p) = last_pid {
                        json!({"worker_alive": dies(p).await})
                    } else {
                        Value::Null
                    }
                }
                other => panic!("unknown op {other}"),
            };
            done.push(json!({"step": step, "result": result}));
        }
        out.push(json!({"name": name, "backoff_base_ms": base, "backoff_max_ms": max, "steps": done}));
    }
    write_json(&dir.join("scenarios.json"), &json!(out));
}

/// Right after the call that spawned it, the grandchild is expected to live.
fn step_expects_alive(done: &[Value]) -> bool {
    done.last().is_some_and(|s| s["step"]["method"] == "spawn")
}
