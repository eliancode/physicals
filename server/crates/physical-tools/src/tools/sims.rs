//! The simulation tools: list and inspect simulators, install and remove them, run a program of one in a project
//! folder, and follow, cancel and clean up after runs. The engine is `physical-sims`; these tools decide what the
//! agent may ask for and say what happened in words it can act on.

use super::{ToolDeps, parse_input};
use crate::workspace;
use crate::{Tool, ToolContext, ToolError};
use async_trait::async_trait;
use physical_sims::{
    Catalog, DEFAULT_TIMEOUT, InstallOpts, MAX_TIMEOUT, Progress, Purpose, Receipt, RunManager,
    RunRequest, RunView, SimError, SimStatus, Simulator, Status, Store, disk_usage, gc, install,
    last_install, uninstall,
};
use physical_types::permissions::Capability;
use serde::Deserialize;
use serde_json::{Value, json};
use std::collections::HashMap;
use std::fmt::Write as _;
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};
use tokio::sync::watch;

const MB: f64 = 1024.0 * 1024.0;
/// The most seconds one call waits for an install or a run to end.
const MAX_WAIT_S: u64 = 300;
const INSTALL_WAIT_S: u64 = 120;
const RUN_WAIT_S: u64 = 60;
const STATUS_LIMIT: usize = 10;
const MAX_STATUS_LIMIT: usize = 50;

/// What the simulation tools need: the store, the catalog, the run manager, and the installs this server started.
#[derive(Clone)]
pub struct SimsDeps {
    pub store: Store,
    pub catalog: Catalog,
    pub runs: RunManager,
    pub installs: InstallJobs,
}

/// What an install reports while it runs, and how it ended.
#[derive(Clone, Default)]
pub struct JobState {
    /// The last progress snapshot the installer published.
    pub progress: Option<Progress>,
    /// `None` while the install runs. Set once, to the receipt or to the error the install ended with.
    pub outcome: Option<Result<Receipt, Arc<SimError>>>,
    /// How long the install took, once it has ended.
    pub finished_in: Option<Duration>,
}

/// The installs this server started, by simulator id. An install runs as a task of its own, so it goes on after the
/// tool call that started it returns; a later call attaches to it instead of starting another.
#[derive(Clone, Default)]
pub struct InstallJobs {
    jobs: Arc<Mutex<HashMap<String, watch::Receiver<JobState>>>>,
}

impl InstallJobs {
    /// The state channel of the install of `entry`: the one already in flight if there is one, else a new install
    /// task. The outcome of the task is also written by `physical-sims` (`last_install`), so nothing is lost when
    /// nobody waits for it.
    fn start_or_attach(
        &self,
        store: Store,
        entry: Simulator,
        force: bool,
    ) -> watch::Receiver<JobState> {
        let mut jobs = self.jobs.lock().unwrap_or_else(|e| e.into_inner());
        if let Some(rx) = jobs
            .get(&entry.id)
            .filter(|rx| rx.borrow().outcome.is_none())
        {
            return rx.clone();
        }
        let (tx, rx) = watch::channel(JobState::default());
        let id = entry.id.clone();
        tokio::spawn(async move {
            let started = Instant::now();
            let progress_tx = tx.clone();
            let result = install(
                &store,
                &entry,
                InstallOpts { force },
                move |p: &Progress| {
                    let p = p.clone();
                    progress_tx.send_modify(|s| s.progress = Some(p));
                },
            )
            .await;
            let outcome = result.map_err(Arc::new);
            tx.send_modify(|s| {
                s.outcome = Some(outcome);
                s.finished_in = Some(started.elapsed());
            });
        });
        jobs.insert(id, rx.clone());
        rx
    }

    /// Registers an install that is in flight without starting one, so tests can check how a call attaches to it.
    #[cfg(test)]
    pub(crate) fn fake_in_flight(&self, id: &str) -> watch::Sender<JobState> {
        let (tx, rx) = watch::channel(JobState::default());
        self.jobs
            .lock()
            .unwrap_or_else(|e| e.into_inner())
            .insert(id.to_string(), rx);
        tx
    }
}

/// Maps a simulation error to a tool error. A mistake the agent or the person can fix (an unknown or uninstalled
/// simulator, a refused program or folder, a busy simulator) is `InvalidInput`; a failure of the machine or the
/// network is `Failed`. The message is the error's own text, which says what to do next.
pub(crate) fn sim_error(e: &SimError) -> ToolError {
    let msg = e.to_string();
    match e {
        SimError::CheckFailed { .. }
        | SimError::Solve(_)
        | SimError::Pypi(_)
        | SimError::Build { .. }
        | SimError::Download(_)
        | SimError::Catalog(_)
        | SimError::Data { .. }
        | SimError::Io { .. } => ToolError::Failed(msg),
        _ => ToolError::InvalidInput(msg),
    }
}

fn wait_arg(tool: &str, wait_s: Option<u64>, default: u64) -> Result<Duration, ToolError> {
    let s = wait_s.unwrap_or(default);
    if s > MAX_WAIT_S {
        return Err(ToolError::InvalidInput(format!(
            "`wait_s` for `{tool}` is {s}; the most is {MAX_WAIT_S} seconds. Use a smaller wait and call again \
             to keep waiting."
        )));
    }
    Ok(Duration::from_secs(s))
}

fn status_name(s: &Status) -> &'static str {
    match s {
        Status::NotInstalled => "not_installed",
        Status::Installing { .. } => "installing",
        Status::Installed { .. } => "installed",
        Status::Outdated { .. } => "outdated",
        Status::Broken { .. } => "broken",
    }
}

fn round1(x: f64) -> f64 {
    (x * 10.0).round() / 10.0
}

fn progress_json(p: Option<&Progress>) -> Value {
    match p {
        None => Value::Null,
        Some(p) => json!({
            "phase": p.phase,
            "packages_done": p.packages_done,
            "packages_total": p.packages_total,
            "bytes_done": p.bytes_done,
            "bytes_total": p.bytes_total,
            "updated_at": p.updated_at,
        }),
    }
}

fn installing_json(id: &str, state: &JobState) -> Value {
    json!({
        "simulator": id,
        "status": "installing",
        "progress": progress_json(state.progress.as_ref()),
        "note": "still installing; call simulator_info later to see when it is done — do not call \
                 install_simulator again",
    })
}

/// A run as the agent sees it: the record without the process ids, the last log lines and the log paths.
fn run_json(view: &RunView) -> Value {
    let mut v = serde_json::to_value(&view.record).unwrap_or(Value::Null);
    if let Some(o) = v.as_object_mut() {
        o.remove("pid");
        o.remove("pid_start_time");
    }
    v["stdout_tail"] = json!(view.stdout_tail);
    v["stderr_tail"] = json!(view.stderr_tail);
    v["log_paths"] = serde_json::to_value(&view.log_paths).unwrap_or(Value::Null);
    v
}

fn run_is_going(view: &RunView) -> bool {
    view.record.state == physical_sims::RunState::Running
}

fn running_note(id: &str) -> String {
    format!(
        "still running; call simulation_status with run_id `{id}` (wait_s up to 300) to see the result — do not \
         start it again"
    )
}

fn table_line(r: &Value) -> String {
    let s = |k: &str| r[k].as_str().unwrap_or("").to_string();
    let size = match r["size_mb"].as_f64() {
        Some(m) if r["size_is_approx"] == true => format!("~{m:.1}"),
        Some(m) => format!("{m:.1}"),
        None => String::new(),
    };
    let domains = r["domains"]
        .as_array()
        .map(|d| {
            d.iter()
                .filter_map(Value::as_str)
                .collect::<Vec<_>>()
                .join(",")
        })
        .unwrap_or_default();
    format!(
        "{:<22} {:<8} {:<13} {:>9} {:<9} {}",
        s("id"),
        s("version"),
        s("status"),
        size,
        s("gpu"),
        domains
    )
}

fn list_table(rows: &[Value]) -> String {
    let mut t = format!(
        "{:<22} {:<8} {:<13} {:>9} {:<9} {}\n",
        "ID", "VERSION", "STATUS", "SIZE MB", "GPU", "DOMAINS"
    );
    for r in rows {
        let _ = writeln!(t, "{}", table_line(r));
    }
    t
}

// ---- read-only tools -------------------------------------------------------------------------------------------

pub struct ListSimulators {
    sims: SimsDeps,
}

impl ListSimulators {
    pub fn new(deps: &ToolDeps) -> Self {
        Self {
            sims: deps.sims.clone(),
        }
    }
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct ListInput {
    domain: Option<String>,
    installed_only: Option<bool>,
}

#[async_trait]
impl Tool for ListSimulators {
    fn name(&self) -> &str {
        "list_simulators"
    }
    fn description(&self) -> &str {
        "List the simulation engines the server can install, with each one's status (not_installed, installing, \
         installed, outdated or broken), version, domains (for example fea or cfd), summary, size in MB (the real \
         size when installed, otherwise an estimate marked size_is_approx), whether it needs a GPU, and any copy \
         found on the system (information only; the server never uses it). Also gives the store's disk use. Read-only. \
         Filter with `domain` (such as `fea`) and `installed_only` (true keeps the simulators with an environment on \
         disk). Use `simulator_info` for the programs and usage notes of one simulator before you run it."
    }
    fn input_schema(&self) -> Value {
        json!({
            "type": "object",
            "properties": {
                "domain": {"type": "string", "description": "Only simulators whose domains include this one."},
                "installed_only": {"type": "boolean", "description": "Only simulators with an environment on disk."}
            },
            "additionalProperties": false
        })
    }
    fn capability(&self) -> Capability {
        Capability::ReadWorkspace
    }
    fn annotations(&self) -> Option<Value> {
        Some(json!({"readOnlyHint": true}))
    }
    async fn call(&self, _ctx: &ToolContext, input: Value) -> Result<Value, ToolError> {
        let input: ListInput = parse_input("list_simulators", input)?;
        let store = &self.sims.store;
        let mut rows = Vec::new();
        for e in self.sims.catalog.all() {
            if let Some(d) = &input.domain
                && !e.domains.contains(d)
            {
                continue;
            }
            let st: SimStatus = physical_sims::status(store, e);
            if input.installed_only.unwrap_or(false) && matches!(st.status, Status::NotInstalled) {
                continue;
            }
            let (size_mb, approx) = match st.status {
                Status::Installed { size_bytes, .. } => (round1(size_bytes as f64 / MB), false),
                _ => (e.approx_size_mb as f64, true),
            };
            rows.push(json!({
                "id": e.id,
                "name": e.name,
                "version": e.version,
                "domains": e.domains,
                "summary": e.summary,
                "status": status_name(&st.status),
                "size_mb": size_mb,
                "size_is_approx": approx,
                "gpu": e.gpu,
                "system_copy": st.system_copy,
            }));
        }
        let table = list_table(&rows);
        let usage = disk_usage(store);
        Ok(json!({
            "count": rows.len(),
            "simulators": rows,
            "table": table,
            "store": usage,
            "note": if rows.is_empty() { "No simulator matches these filters. Call without filters to see the catalog." } else { "" },
        }))
    }
}

pub struct SimulatorInfo {
    sims: SimsDeps,
}

impl SimulatorInfo {
    pub fn new(deps: &ToolDeps) -> Self {
        Self {
            sims: deps.sims.clone(),
        }
    }
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct SimulatorInput {
    simulator: String,
}

#[async_trait]
impl Tool for SimulatorInfo {
    fn name(&self) -> &str {
        "simulator_info"
    }
    fn description(&self) -> &str {
        "Describe one simulator before you run it: the catalog entry (version, domains, homepage, license, channels, \
         the programs that may run and their roles), its status, the receipt of the install (installed_at, size, \
         package count), the outcome of the last install attempt (with its error, if it failed), the environment path, \
         any system copy (not used by the server), and `usage_notes`, which say how to drive the program and what to \
         check. Read-only. An unknown `simulator` id returns an error that lists the known ids."
    }
    fn input_schema(&self) -> Value {
        json!({
            "type": "object",
            "properties": {
                "simulator": {"type": "string", "description": "The simulator id, such as `calculix`."}
            },
            "required": ["simulator"],
            "additionalProperties": false
        })
    }
    fn capability(&self) -> Capability {
        Capability::ReadWorkspace
    }
    fn annotations(&self) -> Option<Value> {
        Some(json!({"readOnlyHint": true}))
    }
    async fn call(&self, _ctx: &ToolContext, input: Value) -> Result<Value, ToolError> {
        let input: SimulatorInput = parse_input("simulator_info", input)?;
        let store = &self.sims.store;
        let entry = self
            .sims
            .catalog
            .require(&input.simulator)
            .map_err(|e| sim_error(&e))?;
        let st = physical_sims::status(store, entry);
        let receipt = match Receipt::read(&store.receipt_path(&entry.id)) {
            Ok(Some(r)) => json!({
                "installed_at": r.installed_at,
                "catalog_version": r.catalog_version,
                "size_bytes": r.size_bytes,
                "packages": r.packages.len(),
                "specs": r.specs,
            }),
            Ok(None) => Value::Null,
            Err(e) => return Err(sim_error(&e)),
        };
        Ok(json!({
            "simulator": entry.id,
            "catalog": entry,
            "status": st,
            "receipt": receipt,
            "last_install": last_install(store, &entry.id),
            "env_path": store.env_dir(&entry.id).display().to_string(),
            "approx_size_mb": entry.approx_size_mb,
            "usage_notes": entry.usage.notes,
            // Any engine's script can write this for motion and plots, so every entry carries it.
            "result_json_format": physical_sim_results::native::GUIDE,
        }))
    }
}

pub struct SimulationStatus {
    sims: SimsDeps,
}

impl SimulationStatus {
    pub fn new(deps: &ToolDeps) -> Self {
        Self {
            sims: deps.sims.clone(),
        }
    }
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct StatusInput {
    run_id: Option<String>,
    wait_s: Option<u64>,
    limit: Option<usize>,
}

#[async_trait]
impl Tool for SimulationStatus {
    fn name(&self) -> &str {
        "simulation_status"
    }
    fn description(&self) -> &str {
        "Read simulation runs. With `run_id`, returns that run: its state (running, succeeded, failed, timed_out, \
         cancelled or lost), exit code, duration, the files it created or changed under its folder, and the last \
         lines of its stdout and stderr. `wait_s` (default 0, max 300) waits for it to end first. Without a run id, \
         lists the most recent runs (`limit`, default 10, max 50). Read-only; it never starts or stops anything."
    }
    fn input_schema(&self) -> Value {
        json!({
            "type": "object",
            "properties": {
                "run_id": {"type": "string", "description": "The id a run_simulation call returned."},
                "wait_s": {"type": "integer", "minimum": 0, "maximum": 300, "description": "Seconds to wait for the run to end (needs run_id)."},
                "limit": {"type": "integer", "minimum": 1, "maximum": 50, "description": "How many recent runs to list (without run_id)."}
            },
            "additionalProperties": false
        })
    }
    fn capability(&self) -> Capability {
        Capability::ReadWorkspace
    }
    fn annotations(&self) -> Option<Value> {
        Some(json!({"readOnlyHint": true}))
    }
    async fn call(&self, _ctx: &ToolContext, input: Value) -> Result<Value, ToolError> {
        let input: StatusInput = parse_input("simulation_status", input)?;
        let runs: &RunManager = &self.sims.runs;
        match input.run_id {
            Some(id) => {
                let wait = wait_arg("simulation_status", input.wait_s, 0)?;
                let view = runs.wait(&id, wait).await.map_err(|e| sim_error(&e))?;
                let mut v = run_json(&view);
                if run_is_going(&view) {
                    v["note"] = json!(running_note(&id));
                }
                Ok(v)
            }
            None => {
                if input.wait_s.is_some() {
                    return Err(ToolError::InvalidInput(
                        "`wait_s` needs a `run_id`: without one, the recent runs are listed and nothing is waited for."
                            .into(),
                    ));
                }
                let limit = input.limit.unwrap_or(STATUS_LIMIT);
                if !(1..=MAX_STATUS_LIMIT).contains(&limit) {
                    return Err(ToolError::InvalidInput(format!(
                        "`limit` must be between 1 and {MAX_STATUS_LIMIT}, got {limit}."
                    )));
                }
                let records = runs.list(limit).map_err(|e| sim_error(&e))?;
                let rows: Vec<Value> = records
                    .iter()
                    .map(|r| {
                        // Reading a run settles it: a process that is gone shows as `lost`, not `running`.
                        let rec = runs
                            .get(&r.id)
                            .map(|v| v.record)
                            .unwrap_or_else(|_| r.clone());
                        json!({
                            "id": rec.id,
                            "simulator": rec.simulator,
                            "program": rec.program,
                            "state": rec.state.as_str(),
                            "started_at": rec.started_at,
                            "duration_s": rec.duration_s,
                            "exit_code": rec.exit_code,
                            "cwd": rec.cwd,
                        })
                    })
                    .collect();
                Ok(json!({
                    "count": rows.len(),
                    "runs": rows,
                    "note": if rows.is_empty() { "No simulation has been run yet." } else { "" },
                }))
            }
        }
    }
}

// ---- tools that change the store ------------------------------------------------------------------------------

pub struct InstallSimulator {
    sims: SimsDeps,
}

impl InstallSimulator {
    pub fn new(deps: &ToolDeps) -> Self {
        Self {
            sims: deps.sims.clone(),
        }
    }
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct InstallInput {
    simulator: String,
    #[serde(default)]
    force: bool,
    wait_s: Option<u64>,
}

#[async_trait]
impl Tool for InstallSimulator {
    fn name(&self) -> &str {
        "install_simulator"
    }
    fn description(&self) -> &str {
        "Install a simulation engine into the server's shared store, so `run_simulation` can use it: it \
         downloads the conda-forge packages (their size is in `simulator_info`; a large one takes minutes) \
         and runs the simulator's smoke check. It never runs by itself: only this tool installs, and \
         `run_simulation` never installs anything. The install runs inside the server, so it goes on after \
         this call returns; the call waits up to `wait_s` (default 120, max 300). If it is still going you \
         get `status: installing` and its progress: call `simulator_info` later, and do not call this again \
         (a second call attaches to the same install). Set `force` to true to reinstall a simulator that is \
         already installed."
    }
    fn input_schema(&self) -> Value {
        json!({
            "type": "object",
            "properties": {
                "simulator": {"type": "string", "description": "The simulator id, from `list_simulators`."},
                "force": {"type": "boolean", "description": "Reinstall even if it is installed. Default false."},
                "wait_s": {"type": "integer", "minimum": 0, "maximum": 300, "description": "Seconds to wait for the install to finish. Default 120."}
            },
            "required": ["simulator"],
            "additionalProperties": false
        })
    }
    fn capability(&self) -> Capability {
        Capability::Simulate
    }
    async fn call(&self, _ctx: &ToolContext, input: Value) -> Result<Value, ToolError> {
        let input: InstallInput = parse_input("install_simulator", input)?;
        let entry = self
            .sims
            .catalog
            .require(&input.simulator)
            .map_err(|e| sim_error(&e))?
            .clone();
        let wait = wait_arg("install_simulator", input.wait_s, INSTALL_WAIT_S)?;
        let mut rx =
            self.sims
                .installs
                .start_or_attach(self.sims.store.clone(), entry.clone(), input.force);
        let waited = match tokio::time::timeout(wait, rx.wait_for(|s| s.outcome.is_some())).await {
            Ok(Ok(s)) => Some((*s).clone()),
            Ok(Err(_)) => {
                return Err(ToolError::Failed(
                    "The install task stopped without a result. Call `simulator_info` to see the last install's \
                     outcome."
                        .into(),
                ));
            }
            Err(_) => None,
        };
        let state = match waited {
            Some(s) => s,
            None => {
                let s = (*rx.borrow()).clone();
                return Ok(installing_json(&entry.id, &s));
            }
        };
        match state.outcome {
            Some(Ok(receipt)) => Ok(json!({
                "simulator": entry.id,
                "status": "installed",
                "version": entry.version,
                "installed_at": receipt.installed_at,
                "size_bytes": receipt.size_bytes,
                "packages": receipt.packages.len(),
                "duration_s": state.finished_in.map(|d| round1(d.as_secs_f64())),
            })),
            Some(Err(e)) => Err(sim_error(&e)),
            None => Ok(installing_json(&entry.id, &state)),
        }
    }
}

pub struct UninstallSimulator {
    sims: SimsDeps,
}

impl UninstallSimulator {
    pub fn new(deps: &ToolDeps) -> Self {
        Self {
            sims: deps.sims.clone(),
        }
    }
}

#[async_trait]
impl Tool for UninstallSimulator {
    fn name(&self) -> &str {
        "uninstall_simulator"
    }
    fn description(&self) -> &str {
        "Remove an installed simulator's environment from the store, freeing its disk space. It is refused while a run \
         or an install uses that simulator; the message says to cancel the run or wait. Files the package cache shares \
         with other installs stay until `clean_simulator_cache`. Reinstall later with `install_simulator`. Only uninstall \
         when the person asks for it or the simulator is broken."
    }
    fn input_schema(&self) -> Value {
        json!({
            "type": "object",
            "properties": {
                "simulator": {"type": "string", "description": "The simulator id."}
            },
            "required": ["simulator"],
            "additionalProperties": false
        })
    }
    fn capability(&self) -> Capability {
        Capability::Simulate
    }
    fn annotations(&self) -> Option<Value> {
        Some(json!({"destructiveHint": true, "readOnlyHint": false}))
    }
    async fn call(&self, _ctx: &ToolContext, input: Value) -> Result<Value, ToolError> {
        let input: SimulatorInput = parse_input("uninstall_simulator", input)?;
        let entry = self
            .sims
            .catalog
            .require(&input.simulator)
            .map_err(|e| sim_error(&e))?;
        let freed = uninstall(&self.sims.store, entry).map_err(|e| sim_error(&e))?;
        Ok(json!({
            "simulator": entry.id,
            "status": "not_installed",
            "freed_bytes": freed,
            "note": "The environment is removed. Shared package cache files stay until clean_simulator_cache.",
        }))
    }
}

pub struct RunSimulation {
    sims: SimsDeps,
}

impl RunSimulation {
    pub fn new(deps: &ToolDeps) -> Self {
        Self {
            sims: deps.sims.clone(),
        }
    }
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct RunInput {
    simulator: String,
    program: String,
    #[serde(default)]
    args: Vec<String>,
    cwd: String,
    question: String,
    decision: String,
    assumptions: String,
    timeout_s: Option<u64>,
    wait_s: Option<u64>,
}

#[async_trait]
impl Tool for RunSimulation {
    fn name(&self) -> &str {
        "run_simulation"
    }
    fn description(&self) -> &str {
        "Run one program of an installed simulator in a folder of the project and return the result, with \
         `program` one of the simulator's programs (see `simulator_info`) and `args` passed as given, with no \
         shell. Simulate only when the run answers a real question about the part (see the briefing): every run \
         states its `question`, the `decision` that depends on the answer, and its `assumptions` (load, fixation, \
         material values for the weak layer direction, safety factor), each short; the person sees them on the \
         card. `cwd` is an absolute path to an existing folder inside the project, where the program runs \
         and where its output files appear; the result lists the files it created or changed. Running never \
         installs: a simulator that is not installed is refused with an error that tells you to call \
         `install_simulator` first, and nothing is downloaded. The call waits up to `wait_s` (default 60, max \
         300); if the run is still going you get its id and `state: running`, so check it with \
         `simulation_status` and do not start it again. `timeout_s` (default 600, max 86400) ends the run \
         after that long."
    }
    fn input_schema(&self) -> Value {
        json!({
            "type": "object",
            "properties": {
                "simulator": {"type": "string", "description": "The installed simulator id."},
                "program": {"type": "string", "description": "A program of the simulator, a bare name such as `ccx`."},
                "args": {"type": "array", "items": {"type": "string"}, "description": "Arguments, one string each. Default []."},
                "cwd": {"type": "string", "description": "Absolute path of the project folder to run in, such as `/home/me/Repos/bracket/sim/study1`."},
                "question": {"type": "string", "maxLength": 200, "description": "What the run should find out, such as `Does the clip hold 20 N without yielding?`."},
                "decision": {"type": "string", "maxLength": 200, "description": "What changes depending on the answer, such as `If not, add a rib`."},
                "assumptions": {"type": "string", "maxLength": 400, "description": "Load, fixation and material values, such as `20 N at the tip, base fixed, PETG E=1.9 GPa across layers, safety factor 2`."},
                "timeout_s": {"type": "integer", "minimum": 1, "maximum": 86400, "description": "Time limit in seconds. Default 600."},
                "wait_s": {"type": "integer", "minimum": 0, "maximum": 300, "description": "Seconds to wait for the run to end. Default 60."}
            },
            "required": ["simulator", "program", "cwd", "question", "decision", "assumptions"],
            "additionalProperties": false
        })
    }
    fn capability(&self) -> Capability {
        Capability::Simulate
    }
    async fn call(&self, ctx: &ToolContext, input: Value) -> Result<Value, ToolError> {
        let input: RunInput = parse_input("run_simulation", input)?;
        let cwd = workspace::resolve_folder(&ctx.roots, &input.cwd).await?;
        workspace::ensure_writable(&cwd).await?;
        let timeout = match input.timeout_s {
            None => DEFAULT_TIMEOUT,
            Some(s) => {
                let d = Duration::from_secs(s);
                if s == 0 || d > MAX_TIMEOUT {
                    return Err(ToolError::InvalidInput(format!(
                        "`timeout_s` must be between 1 and {} seconds, got {s}.",
                        MAX_TIMEOUT.as_secs()
                    )));
                }
                d
            }
        };
        let wait = wait_arg("run_simulation", input.wait_s, RUN_WAIT_S)?;
        let record = self
            .sims
            .runs
            .start(RunRequest {
                simulator: input.simulator.clone(),
                program: input.program.clone(),
                args: input.args,
                cwd,
                timeout,
                purpose: Purpose {
                    question: input.question,
                    decision: input.decision,
                    assumptions: input.assumptions,
                },
            })
            .await
            .map_err(|e| sim_error(&e))?;
        let view = self
            .sims
            .runs
            .wait(&record.id, wait)
            .await
            .map_err(|e| sim_error(&e))?;
        let mut v = run_json(&view);
        if run_is_going(&view) {
            v["note"] = json!(running_note(&record.id));
        }
        Ok(v)
    }
}

pub struct CancelSimulation {
    sims: SimsDeps,
}

impl CancelSimulation {
    pub fn new(deps: &ToolDeps) -> Self {
        Self {
            sims: deps.sims.clone(),
        }
    }
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct CancelInput {
    run_id: String,
}

#[async_trait]
impl Tool for CancelSimulation {
    fn name(&self) -> &str {
        "cancel_simulation"
    }
    fn description(&self) -> &str {
        "Stop a running simulation by its `run_id`: the program gets SIGTERM, then SIGKILL after 10 seconds. The result is the \
         run's final record, with state `cancelled`. A run that has already ended is refused, and its result is in \
         `simulation_status`. Cancel only when the person asks, or when the run is clearly stuck; files it already wrote stay."
    }
    fn input_schema(&self) -> Value {
        json!({
            "type": "object",
            "properties": {
                "run_id": {"type": "string", "description": "The id a run_simulation call returned."}
            },
            "required": ["run_id"],
            "additionalProperties": false
        })
    }
    fn capability(&self) -> Capability {
        Capability::Simulate
    }
    fn annotations(&self) -> Option<Value> {
        Some(json!({"destructiveHint": true, "readOnlyHint": false}))
    }
    async fn call(&self, _ctx: &ToolContext, input: Value) -> Result<Value, ToolError> {
        let input: CancelInput = parse_input("cancel_simulation", input)?;
        let view = self
            .sims
            .runs
            .cancel(&input.run_id)
            .await
            .map_err(|e| sim_error(&e))?;
        Ok(run_json(&view))
    }
}

pub struct CleanSimulatorCache {
    sims: SimsDeps,
}

impl CleanSimulatorCache {
    pub fn new(deps: &ToolDeps) -> Self {
        Self {
            sims: deps.sims.clone(),
        }
    }
}

#[async_trait]
impl Tool for CleanSimulatorCache {
    fn name(&self) -> &str {
        "clean_simulator_cache"
    }
    fn description(&self) -> &str {
        "Empty the package cache of the simulation store and report the bytes freed. Installed simulators are not touched: \
         files they still use stay on disk, and only unused downloads are removed. Refused while an install is running. \
         Use it when the disk is short; the next install downloads what it needs again."
    }
    fn input_schema(&self) -> Value {
        json!({"type": "object", "properties": {}, "additionalProperties": false})
    }
    fn capability(&self) -> Capability {
        Capability::Simulate
    }
    fn annotations(&self) -> Option<Value> {
        Some(json!({"destructiveHint": true, "readOnlyHint": false}))
    }
    async fn call(&self, _ctx: &ToolContext, _input: Value) -> Result<Value, ToolError> {
        let freed = gc(&self.sims.store).map_err(|e| sim_error(&e))?;
        Ok(json!({
            "freed_bytes": freed,
            "note": "Cache files that an installed simulator still uses stay until it is uninstalled.",
        }))
    }
}

#[cfg(test)]
mod tests;
